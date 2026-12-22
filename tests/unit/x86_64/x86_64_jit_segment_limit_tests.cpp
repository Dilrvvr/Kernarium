// SPDX-License-Identifier: GPL-2.0-or-later
/* FS and GS limits in a 32-bit process: an access the descriptor refuses raises
 * #GP, whether the segment was limited before the code was translated or the
 * limit arrived later. A flat segment needs no check, so translations are kept
 * apart by which of the two can refuse. */
#include "cpu/execution_types.hpp"
#include "cpu/x86_64/cpu_state.hpp"
#include "cpu/x86_64/jit/fex_engine.hpp"
#include "cpu/x86_64/segments.hpp"
#include "platform/apple/host_features.hpp"

#include "jit_flat_memory.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <vector>

namespace {

namespace x86_64 = uml::cpu::x86_64;
using uml::cpu::ExitReason;

constexpr std::uint64_t code_base = 0x20000;
constexpr std::uint64_t second_base = 0x30000;
constexpr std::uint64_t stack_top = 0x8000;
/* Every descriptor's base: an access at offset n reads linear 0x1000 + n. */
constexpr std::uint64_t segment_base = 0x1000;
constexpr unsigned long generation = 1;

/* 32-bit data descriptors with that base, present for CPL 3. */
constexpr std::uint64_t flat = 0x00cf'f300'1000'ffffULL;
constexpr std::uint64_t page = 0x0040'f300'1000'0fffULL;
constexpr std::uint64_t page_read_only = 0x0040'f100'1000'0fffULL;
constexpr std::uint64_t page_expand_down = 0x0040'f700'1000'0fffULL;

/* The TLS selectors of GDT entries 12 and 13. */
constexpr std::uint16_t first_tls = 0x63;
constexpr std::uint16_t second_tls = 0x6b;

int failures;
int cases;

void expect(bool condition, const char* name, const char* what) {
    ++cases;
    if (condition)
        return;
    std::printf("FAIL %s: %s\n", name, what);
    ++failures;
}

struct Task {
    std::uint16_t fs{};
    std::uint16_t gs{first_tls};
    std::uint64_t first{flat};
    std::uint64_t second{flat};
};

/* Address spaces the engine was told are gone. */
unsigned long departed_generation = 0;

bool live(unsigned long id) noexcept { return id != departed_generation; }

/* One engine over one memory, so that each run finds the translations the
 * earlier ones left. */
class Machine {
public:
    explicit Machine(std::size_t maximum_spaces = 0)
        : engine_{uml::platform::apple::probed_host_capabilities(),
              {.maximum_spaces = maximum_spaces, .generation_live = &live}} {
        code_ = reinterpret_cast<std::uint8_t*>(memory_.add_region(code_base, 0x1000, true));
        second_ = reinterpret_cast<std::uint8_t*>(memory_.add_region(second_base, 0x1000, true, true));
        data_ = reinterpret_cast<std::uint8_t*>(memory_.add_region(0, 0x10000, false));
    }

    /* What the runtime hands the engine before each run of an address space. */
    void start(unsigned long id) {
        std::uint64_t seen_mapping = 0;
        std::uint64_t seen_code = 0;
        if (!engine_.consumed_sequences(id, x86_64::ExecutionMode::compat32, seen_mapping, seen_code))
            engine_.apply_changes(id, x86_64::ExecutionMode::compat32,
                {.mapping_sequence = 1, .code_sequence = 1}, false);
    }

    [[nodiscard]] const x86_64::jit::FexEngine& engine() const { return engine_; }

    /* Places `bytes` and `int 0x80` behind them at code_base + `at`. */
    void place(std::size_t at, std::initializer_list<std::uint8_t> bytes) {
        std::memcpy(code_ + at, bytes.begin(), bytes.size());
        code_[at + bytes.size()] = 0xcd;
        code_[at + bytes.size() + 1] = 0x80;
    }

    /* Places `bytes` at second_base, a page a store may reach. */
    void place_second(std::initializer_list<std::uint8_t> bytes) {
        std::memcpy(second_, bytes.begin(), bytes.size());
    }

    /* Runs the code at `at`. A refused access stops at `fault` bytes into it
     * with #GP(0); a negative `fault` expects the system call. */
    void run(const char* name, std::size_t at, const Task& task, int fault, std::uint32_t esi = 0,
        unsigned long id = generation) {
        start(id);
        x86_64::CpuState cpu{};
        cpu.execution_mode = x86_64::ExecutionMode::compat32;
        cpu.segment_selectors = {0x2b, 0x23, 0x2b, 0x2b, task.fs, task.gs};
        cpu.tls_descriptors[0] = task.first;
        cpu.tls_descriptors[1] = task.second;
        if (x86_64::enter_segments(cpu)) {
            expect(false, name, "did not enter its segments");
            return;
        }
        cpu.fs_base = task.fs != 0 ? segment_base : 0;
        cpu.gs_base = task.gs != 0 ? segment_base : 0;
        cpu.rip = code_base + at;
        cpu.gpr(x86_64::Register::rsp) = stack_top;
        cpu.gpr(x86_64::Register::rax) = 0x1234'5678;
        cpu.gpr(x86_64::Register::rsi) = esi;
        const auto result = engine_.run(cpu, memory_,
            {
                .generation = id,
                .instruction_budget = 100,
                .execution_context = nullptr,
                .interrupt = &interrupt_,
                .orders_stores = false,
                .single_instruction = false,
            });
        eax_ = static_cast<std::uint32_t>(cpu.gpr(x86_64::Register::rax));
        if (fault < 0) {
            expect(result.execution.reason == ExitReason::system_call, name,
                "did not run to the system call");
            return;
        }
        expect(result.execution.reason == ExitReason::breakpoint &&
                result.execution.syndrome == 13 && result.error_code == 0,
            name, "raised no #GP(0)");
        expect(cpu.rip == code_base + at + static_cast<unsigned>(fault), name,
            "stopped at another instruction");
    }

    /* EAX where the last run stopped. */
    [[nodiscard]] std::uint32_t eax() const { return eax_; }

    [[nodiscard]] std::uint32_t data(std::size_t offset) const {
        std::uint32_t value = 0;
        std::memcpy(&value, data_ + segment_base + offset, sizeof value);
        return value;
    }

private:
    uml::testing::FlatMemory memory_;
    x86_64::jit::FexEngine engine_;
    uml::cpu::InterruptToken interrupt_{};
    std::uint32_t eax_{};
    std::uint8_t* code_{};
    std::uint8_t* second_{};
    std::uint8_t* data_{};
};

/* mov ecx, 0x63; mov gs, ecx; mov eax, gs:[0x10]. */
constexpr std::initializer_list<std::uint8_t> set_up_tls = {
    0xb9, 0x63, 0x00, 0x00, 0x00, 0x8e, 0xe9, 0x65, 0xa1, 0x10, 0x00, 0x00, 0x00};

/* A 32-bit process starts with FS and GS null and then sets up its TLS, one
 * space all along. */
void test_process_start() {
    Machine machine;
    machine.place(0x000, {0x90});
    machine.place(0x010, set_up_tls);
    machine.place(0x020, {0x65, 0xa1, 0x10, 0x00, 0x00, 0x00});
    const Task none{.gs = 0};
    machine.run("start, before the TLS", 0x000, none, -1);
    machine.run("start, the TLS set-up", 0x010, none, -1);
    machine.run("start, a flat GS access", 0x020, {}, -1);
    expect(machine.engine().space_count() == 1, "process start", "made more than one space");

    /* A check that comes back needs a space of its own, and still refuses. */
    machine.run("null GS after the TLS", 0x020, none, 0);
    machine.run("limited GS after the TLS", 0x020, {.first = page_read_only}, -1);
    expect(machine.engine().space_count() == 2, "process start", "made no space for the checks");

    /* A new process takes the space of one that is gone, whatever it checked. */
    departed_generation = generation;
    machine.run("next process, before the TLS", 0x000, none, -1, 0, generation + 1);
    machine.run("next process, the TLS set-up", 0x010, none, -1, 0, generation + 1);
    expect(machine.engine().space_count() == 2 && machine.engine().recycled_spaces() == 1,
        "next process", "built a space beside one that is gone");
    departed_generation = 0;
}

/* Two 32-bit processes on the two spaces of an iOS executor. */
void test_two_processes() {
    Machine machine{2};
    machine.place(0x000, {0x90});
    machine.place(0x010, set_up_tls);
    machine.place(0x020, {0x65, 0xa1, 0x10, 0x00, 0x00, 0x00});
    for (const auto id : {generation, generation + 1}) {
        machine.run("two processes, before the TLS", 0x000, {.gs = 0}, -1, 0, id);
        machine.run("two processes, the TLS set-up", 0x010, {.gs = 0}, -1, 0, id);
    }
    for (int round = 0; round < 4; ++round)
        for (const auto id : {generation, generation + 1})
            machine.run("two processes, a switch", 0x020, {}, -1, 0, id);
    expect(machine.engine().space_count() == 2 && machine.engine().evicted_spaces() == 0,
        "two processes", "evicted a space");
}

/* Code written under one set of checks and run under another, within one
 * run(), which a load of GS does not leave. */
void test_code_write_across_spaces() {
    Machine machine;
    /* mov eax, 1; ret */
    machine.place_second({0xb8, 0x01, 0x00, 0x00, 0x00, 0xc3});
    machine.place(0x000,
        {0xe8, 0xfb, 0xff, 0x00, 0x00,                   // call second
            0xb9, 0x6b, 0x00, 0x00, 0x00, 0x8e, 0xe9,    // mov gs, 0x6b (limited)
            0xc6, 0x05, 0x01, 0x00, 0x03, 0x00, 0x02,    // mov byte [second + 1], 2
            0xb9, 0x63, 0x00, 0x00, 0x00, 0x8e, 0xe9,    // mov gs, 0x63 (flat)
            0xe8, 0xe1, 0xff, 0x00, 0x00});              // call second
    machine.run("code written across spaces", 0x000, {.second = page}, -1);
    expect(machine.eax() == 2, "code written across spaces", "ran the code as it was");
    expect(machine.engine().space_count() == 2, "code written across spaces", "did not change spaces");
}

} // namespace

int main() {
    test_process_start();
    test_two_processes();
    test_code_write_across_spaces();

    Machine machine;
    /* mov eax, gs:[moffs] and mov gs:[moffs], eax. */
    machine.place(0x000, {0x65, 0xa1, 0x10, 0x00, 0x00, 0x00});
    machine.place(0x010, {0x65, 0xa1, 0xfc, 0x0f, 0x00, 0x00});
    machine.place(0x020, {0x65, 0xa1, 0xfd, 0x0f, 0x00, 0x00});
    machine.place(0x030, {0x65, 0xa3, 0x00, 0x10, 0x00, 0x00});
    machine.place(0x040, {0x65, 0xa1, 0x00, 0x10, 0x00, 0x00});
    machine.place(0x050, {0x65, 0xa3, 0x10, 0x00, 0x00, 0x00});
    /* mov eax, gs:[esi]. */
    machine.place(0x060, {0x65, 0x8b, 0x06});
    /* mov eax, fs:[0] and mov eax, fs:[0x1000]. */
    machine.place(0x070, {0x64, 0xa1, 0x00, 0x00, 0x00, 0x00});
    machine.place(0x080, {0x64, 0xa1, 0x00, 0x10, 0x00, 0x00});
    /* mov ecx, 0x6b; mov gs, ecx; mov eax, gs:[0x1000]. */
    machine.place(
        0x090, {0xb9, 0x6b, 0x00, 0x00, 0x00, 0x8e, 0xe9, 0x65, 0xa1, 0x00, 0x10, 0x00, 0x00});

    const Task flat_gs{};
    const Task page_gs{.first = page};
    machine.run("flat GS", 0x000, flat_gs, -1);
    machine.run("page GS, last doubleword", 0x010, page_gs, -1);
    machine.run("page GS, across the limit", 0x020, page_gs, 0);
    machine.run("page GS, store past the limit", 0x030, page_gs, 0);
    expect(machine.data(0x1000) == 0, "page GS, store past the limit", "wrote memory");
    machine.run("page GS, register offset", 0x060, page_gs, 0, 0x2000);
    machine.run("read-only GS, load", 0x000, {.first = page_read_only}, -1);
    machine.run("read-only GS, store", 0x050, {.first = page_read_only}, 0);
    expect(machine.data(0x10) == 0, "read-only GS, store", "wrote memory");
    machine.run("expand-down GS, below", 0x000, {.first = page_expand_down}, 0);
    machine.run("expand-down GS, above", 0x040, {.first = page_expand_down}, -1);
    machine.run("null FS", 0x070, flat_gs, 0);
    machine.run("page FS, inside", 0x070, {.fs = second_tls, .second = page}, -1);
    machine.run("page FS, outside", 0x080, {.fs = second_tls, .second = page}, 0);

    /* The same translation point under each kind of segment in turn. */
    machine.run("flat, then page: flat", 0x040, flat_gs, -1);
    machine.run("flat, then page: page", 0x040, page_gs, 0);
    machine.run("flat, then page: flat again", 0x040, flat_gs, -1);

    /* A load inside the run changes what the code behind it may reach. */
    machine.run("load of a limited GS", 0x090, {.second = page}, 7);
    machine.run("load of a flat GS", 0x090, {.first = page}, -1);

    std::printf("x86-64 JIT segment limits: %d checks, %d failed\n", cases, failures);
    return failures == 0 ? 0 : 1;
}
