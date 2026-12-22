// SPDX-License-Identifier: GPL-2.0-or-later
/* 64-bit mode ignores the operand-size prefix on a near branch, as an Intel
 * processor does: a displacement stays 32 bits, so the instruction keeps its
 * length, and a target and a return address stay 64 bits. */
#include "cpu/execution_types.hpp"
#include "cpu/x86_64/cpu_state.hpp"
#include "cpu/x86_64/jit/fex_engine.hpp"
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

/* Above 4 GiB, so a target cut to 16 or 32 bits leaves the code. */
constexpr std::uint64_t code_base = 0x1'0002'0000ULL;
constexpr std::uint64_t stack_top = 0x1'0004'0800ULL;
constexpr std::uint64_t target = code_base + 0x40;
constexpr std::uint64_t pointer_slot = code_base + 0x800;
constexpr unsigned long generation = 1;

int failures;
int cases;

void expect(bool condition, const char* name, const char* what) {
    ++cases;
    if (condition)
        return;
    std::printf("FAIL %s: %s\n", name, what);
    ++failures;
}

struct Branch {
    const char* name;
    /* Flag setup before the branch, then the branch itself. */
    std::vector<std::uint8_t> before;
    std::vector<std::uint8_t> bytes;
    /* A rel8 or rel32 field to fill in with the distance to the target. */
    std::size_t displacement;
    bool taken;
    /* How far the branch moves RSP. */
    int stack;
};

/* Runs the branch, with `mov ecx, 2; int 0x80` behind it and `mov ecx, 1;
 * int 0x80` at the target. */
void run(const Branch& branch) {
    uml::testing::FlatMemory memory;
    auto* code = reinterpret_cast<std::uint8_t*>(memory.add_region(code_base, 0x1000, true));
    auto* stack = memory.add_region(stack_top - 0x800, 0x1000, false);

    std::vector<std::uint8_t> bytes{branch.before};
    const std::size_t at = bytes.size();
    bytes.insert(bytes.end(), branch.bytes.begin(), branch.bytes.end());
    const std::size_t after = bytes.size();
    if (branch.displacement != 0) {
        const auto distance = static_cast<std::int32_t>(
            static_cast<std::int64_t>(target) - static_cast<std::int64_t>(code_base + after));
        std::memcpy(bytes.data() + at + branch.bytes.size() - branch.displacement, &distance,
            branch.displacement);
    }
    bytes.insert(bytes.end(), {0xb9, 0x02, 0x00, 0x00, 0x00, 0xcd, 0x80});
    std::memcpy(code, bytes.data(), bytes.size());
    const std::uint8_t landing[] = {0xb9, 0x01, 0x00, 0x00, 0x00, 0xcd, 0x80};
    std::memcpy(code + (target - code_base), landing, sizeof landing);
    std::memcpy(code + (pointer_slot - code_base), &target, sizeof target);
    /* What a RET pops. */
    std::memcpy(stack + 0x800, &target, sizeof target);

    x86_64::jit::FexEngine engine{uml::platform::apple::probed_host_capabilities(), {}};
    uml::cpu::InterruptToken interrupt{};
    std::uint64_t seen_mapping = 0;
    std::uint64_t seen_code = 0;
    if (!engine.consumed_sequences(
            generation, x86_64::ExecutionMode::long64, seen_mapping, seen_code))
        engine.apply_changes(generation, x86_64::ExecutionMode::long64,
            {.mapping_sequence = 1, .code_sequence = 1}, false);
    x86_64::CpuState cpu{};
    cpu.execution_mode = x86_64::ExecutionMode::long64;
    cpu.rip = code_base;
    cpu.gpr(x86_64::Register::rax) = target;
    cpu.gpr(x86_64::Register::rsp) = stack_top;
    const auto result = engine
                            .run(cpu, memory,
                                {
                                    .generation = generation,
                                    .instruction_budget = 100,
                                    .execution_context = nullptr,
                                    .interrupt = &interrupt,
                                    .orders_stores = false,
                                    .single_instruction = false,
                                })
                            .execution;

    expect(result.reason == ExitReason::system_call, branch.name, "did not run to a system call");
    expect(cpu.gpr(x86_64::Register::rcx) == (branch.taken ? 1U : 2U), branch.name,
        "went the other way");
    expect(cpu.rip == (branch.taken ? target : code_base + after) + 7, branch.name,
        "stopped elsewhere");
    std::uint64_t pushed = 0;
    std::memcpy(&pushed, stack + 0x800 - sizeof pushed, sizeof pushed);
    expect(cpu.gpr(x86_64::Register::rsp) == stack_top + branch.stack, branch.name,
        "moved RSP by another size");
    if (branch.stack < 0)
        expect(pushed == code_base + after, branch.name, "pushed another return address");
}

/* The pointer a RIP-relative branch reads. */
std::vector<std::uint8_t> through_memory(std::uint8_t modrm) {
    constexpr std::size_t length = 7;
    const auto distance = static_cast<std::int32_t>(pointer_slot - (code_base + length));
    std::vector<std::uint8_t> bytes{0x66, 0xff, modrm, 0, 0, 0, 0};
    std::memcpy(bytes.data() + 3, &distance, sizeof distance);
    return bytes;
}

} // namespace

int main() {
    /* xor edx, edx sets ZF; or edx, 1 clears it. */
    const std::vector<std::uint8_t> set{0x31, 0xd2};
    const std::vector<std::uint8_t> clear{0x83, 0xca, 0x01};
    const Branch branches[] = {
        {"66 E9 JMP rel32", {}, {0x66, 0xe9, 0, 0, 0, 0}, 4, true, 0},
        {"66 E8 CALL rel32", {}, {0x66, 0xe8, 0, 0, 0, 0}, 4, true, -8},
        {"66 0F 84 JZ rel32, taken", set, {0x66, 0x0f, 0x84, 0, 0, 0, 0}, 4, true, 0},
        {"66 0F 84 JZ rel32, not taken", clear, {0x66, 0x0f, 0x84, 0, 0, 0, 0}, 4, false, 0},
        {"66 EB JMP rel8", {}, {0x66, 0xeb, 0}, 1, true, 0},
        {"66 74 JZ rel8, taken", set, {0x66, 0x74, 0}, 1, true, 0},
        {"66 FF /2 CALL rax", {}, {0x66, 0xff, 0xd0}, 0, true, -8},
        {"66 FF /2 CALL [rip]", {}, through_memory(0x15), 0, true, -8},
        {"66 FF /4 JMP rax", {}, {0x66, 0xff, 0xe0}, 0, true, 0},
        {"66 FF /4 JMP [rip]", {}, through_memory(0x25), 0, true, 0},
        {"66 C3 RET", {}, {0x66, 0xc3}, 0, true, 8},
        {"66 C2 RET imm16", {}, {0x66, 0xc2, 0x08, 0x00}, 0, true, 16},
    };
    for (const auto& branch : branches)
        run(branch);
    std::printf("x86-64 JIT near branches with 66h: %d checks, %d failed\n", cases, failures);
    return failures == 0 ? 0 : 1;
}
