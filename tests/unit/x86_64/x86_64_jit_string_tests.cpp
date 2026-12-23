// SPDX-License-Identifier: GPL-2.0-or-later
/* REP STOS and REP MOVS: the elements and registers that x86's
 * one-element-at-a-time definition leaves, over every element size, both
 * directions, unaligned starts and overlapping copies, in long mode, under its
 * address-size prefix and in compatibility mode; a fault between two elements,
 * which needs pages a native test cannot take away; and a fill over code that
 * was translated. The JIT runs them in the host, except under the prefix,
 * where it translates the loop. */
#include "cpu/execution_types.hpp"
#include "cpu/x86_64/cpu_state.hpp"
#include "cpu/x86_64/jit/fex_engine.hpp"
#include "platform/apple/host_features.hpp"

#include "jit_flat_memory.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <string>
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

    Machine(Form program_form, const std::vector<std::uint8_t>& program, bool writable_code = false)
        : form{program_form} {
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
        return engine
            .run(cpu, memory,
                {
                    .generation = generation,
                    .instruction_budget = 1U << 24U,
                    .execution_context = nullptr,
                    .interrupt = &interrupt,
                    .orders_stores = false,
                    .single_instruction = false,
                })
            .execution;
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
                        std::int64_t{63}, std::int64_t{64}, std::int64_t{65}, std::int64_t{-33},
                        std::int64_t{0x1800}})
                    for (const auto count :
                        {std::uint64_t{1}, std::uint64_t{2}, std::uint64_t{3}, std::uint64_t{9},
                            std::uint64_t{64}, std::uint64_t{700}, std::uint64_t{1500}})
                        for (const std::uint64_t at :
                            {std::uint64_t{0x201}, 2 * page - 3 * element}) {
                            const auto source = data_base + at + (backward ? 3 * page : 0);
                            strings.check(source + static_cast<std::uint64_t>(distance), source,
                                count,
                                "count " + std::to_string(count) + " distance " +
                                    std::to_string(distance) + " at " + std::to_string(at));
                        }
            }
        }
}

/* A fill whose element number `before` (from 0) is the first that the pages
 * refuse, because they are absent or read-only, above an ascending fill or
 * below a descending one. `skew` bytes short of the boundary, that element
 * straddles it and none of it is stored. */
void fill_fault(Form form, unsigned element, bool backward, bool read_only, std::uint64_t before,
    std::uint64_t skew) {
    constexpr std::uint64_t after = 5;
    constexpr std::size_t writable = 2 * page;
    const std::string label = std::string{name_of(form)} + ", rep stos" + std::to_string(element) +
        (backward ? " downwards" : "") + " into " + (read_only ? "read-only" : "nothing") +
        " after " + std::to_string(before) + " elements, skew " + std::to_string(skew);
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
    expect(result.fault.access == MemoryAccess::write, label, "access");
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
                             std::uint64_t{3}, std::uint64_t{page / element + 3}}) {
                        if (backward && before == 0)
                            continue;
                        fill_fault(form, element, backward, read_only, before, 0);
                        if (element > 1 && !backward)
                            fill_fault(form, element, backward, read_only, before, 1);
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

/* Calls a function, fills the immediate it returns and calls it again. */
void fill_over_a_translated_function(Form form, unsigned element, bool backward) {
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
    put(program, {0xb9});
    put32(program, immediate / element);
    string_instruction(program, form, false, element, backward);
    put(program, {0xff, 0xd6});
    end_program(program);

    Machine machine{form, program};
    auto* function = machine.memory.add_region(function_base, page, true, true);
    machine.memory.add_region(stack_base, page, false);
    std::vector<std::uint8_t> body;
    load_value(body, form, 0x11);
    body.push_back(0xc3);
    std::memcpy(function, body.data(), body.size());

    auto cpu = state_of(form, 0, 0, 0);
    const auto result = machine.run(cpu);
    const std::string label = std::string{name_of(form)} + ", rep stos" + std::to_string(element) +
        (backward ? " downwards" : "") + " over a translated function";
    expect(result.reason == ExitReason::system_call, label, "reason");
    const std::uint64_t old_value = form == Form::compat32 ? 0x11111111 : 0x1111111111111111;
    const std::uint64_t new_value = form == Form::compat32 ? 0x22222222 : 0x2222222222222222;
    expect(cpu.gpr(Register::rbx) == old_value, label, "before", cpu.gpr(Register::rbx), old_value);
    expect(cpu.gpr(Register::rax) == new_value, label, "after", cpu.gpr(Register::rax), new_value);
}

/* Fills the HLTs that follow it with NOPs, in the unit that is running. */
void fill_over_the_running_unit(Form form, unsigned element) {
    const unsigned halts = form == Form::compat32 ? 4 : 8;
    std::vector<std::uint8_t> program;
    load_value(program, form, 0x90);
    put(program, {0xb9});
    put32(program, halts / element);
    put(program, {0xbf});
    const auto target_at = program.size();
    put32(program, 0);
    string_instruction(program, form, false, element, false);
    const std::uint32_t target = static_cast<std::uint32_t>(code_base + program.size());
    std::memcpy(program.data() + target_at, &target, sizeof target);
    program.insert(program.end(), halts, 0xf4);
    end_program(program);

    Machine machine{form, program, true};
    auto cpu = state_of(form, 0, 0, 0);
    const auto result = machine.run(cpu);
    const std::string label = std::string{name_of(form)} + ", rep stos" + std::to_string(element) +
        " over the running unit";
    expect(result.reason == ExitReason::system_call, label, "reason");
    expect(cpu.gpr(Register::rcx) == 0, label, "RCX", cpu.gpr(Register::rcx), 0);
}

void fills_over_code() {
    for (const auto form : forms)
        for (const unsigned element : {1U, 2U, 4U, 8U}) {
            if (element == 8 && form == Form::compat32)
                continue;
            fill_over_a_translated_function(form, element, false);
            fill_over_a_translated_function(form, element, true);
            fill_over_the_running_unit(form, element);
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
    fill_faults();
    empty_fill_of_nothing();
    fills_over_code();
    std::printf("%s: %d checks, %d failed\n", failures == 0 ? "PASS" : "FAIL", cases, failures);
    return failures == 0 ? 0 : 1;
}
