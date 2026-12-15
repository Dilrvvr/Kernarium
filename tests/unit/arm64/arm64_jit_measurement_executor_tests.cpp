// SPDX-License-Identifier: GPL-2.0-or-later

#include "arm64_jit_a32_test_support.hpp"
#include "runtime_test_route.hpp"

#include "cpu/arm64/jit/jit_cache_geometry.hpp"
#include "cpu/arm64/jit/jit_measurement.hpp"
#include "cpu/arm64/jit/jit_publication.hpp"

#include <array>
#include <charconv>
#include <string>
#include <string_view>

namespace {

namespace arm64 = uml::cpu::arm64;
namespace aarch32 = arm64::aarch32;
using namespace uml::emulator::tests::a32;
using uml::testing::require;

std::uint64_t value(std::string_view line, const char* field) {
    const auto key = std::string{" "} + field + '=';
    const auto index = line.find(key);
    require(index != std::string_view::npos, key);
    const auto start = line.data() + index + key.size();
    std::uint64_t number{};
    require(std::from_chars(start, line.data() + line.size(), number).ec == std::errc{}, key);
    return number;
}

std::string timing() {
    std::array<char, 8192> line{};
    const auto used = arm64::format_jit_time(line.data(), line.size(), "snap");
    require(used < line.size(), "timing report fits");
    return {line.data(), used};
}

std::string census() {
    std::array<char, 8192> line{};
    const auto used = arm64::format_jit_measurement(line.data(), line.size(), "snap", 0, 0);
    require(used < line.size(), "census report fits");
    return {line.data(), used};
}

void a32_executor_counts_svc_and_fault_separately(Fixture& fixture) {
    constexpr std::size_t svc_offset = 0x1e40;
    constexpr std::size_t fault_offset = svc_offset + 8;
    fixture.code32(svc_offset, {0xe280'0001U, 0xef00'0000U}); // ADD, SVC
    fixture.code32(fault_offset, {0xe591'0000U}); // LDR r0, [r1]
    auto engine = uml::cpu::make_cpu_engine(uml::cpu::EngineKind::jit);
    require(engine != nullptr && engine->kind() == uml::cpu::EngineKind::jit);

    auto cpu = Fixture::task(false, svc_offset);
    const auto before = census();
    const auto svc = fixture.run_on(*engine, cpu);
    const auto after_svc = census();
    require(svc.reason == uml::cpu::ExitReason::system_call && svc.retired_instructions == 2 &&
            cpu.registers[0] == 1 && cpu.pc == aarch32::a32_key(code_base + fault_offset),
        "the measured AArch32 ADD/SVC did not retire both words");
    require(value(after_svc, "a32_retired") == value(before, "a32_retired") + 2 &&
            value(after_svc, "a32_end_system_call") == value(before, "a32_end_system_call") + 1 &&
            value(after_svc, "a32_end_fault") == value(before, "a32_end_fault"),
        "the live AArch32 SVC did not count two retirements and one syscall");

    constexpr std::uint32_t unmapped = 0x7000'0000U;
    cpu = Fixture::task(false, fault_offset);
    cpu.registers[1] = unmapped;
    const auto fault = fixture.run_on(*engine, cpu);
    const auto after_fault = census();
    require(fault.reason == uml::cpu::ExitReason::memory_fault && fault.retired_instructions == 0 &&
            fault.fault.address == unmapped && cpu.pc == aarch32::a32_key(code_base + fault_offset),
        "the measured AArch32 fault did not preserve the faulting PC");
    require(value(after_fault, "a32_retired") == value(after_svc, "a32_retired") &&
            value(after_fault, "a32_end_system_call") == value(after_svc, "a32_end_system_call") &&
            value(after_fault, "a32_end_fault") == value(after_svc, "a32_end_fault") + 1,
        "the live AArch32 fault did not count one fault and no retirement");
}

void loop_and_retry(Fixture& fixture) {
  // add r0, r0, #1; b back to the add.
    fixture.code32(0, {0xe280'0001U, 0xeaff'fffdU});
    auto cpu = Fixture::task(false);
    const auto loop = fixture.run(cpu, 64);
    require(loop.retired_instructions > 0, "the loop runs");
    auto line = timing();
    const auto main_compile = value(line, "a32_compile_ticks");
    require(value(line, "a32_probe_compiles") >= 1 &&
            value(line, "a32_probe_ticks") <= main_compile &&
            value(line, "a32_decode_ticks") <= main_compile,
        "loop probe and both decodes are nested in compile");

  // Visit distinct blocks with ordinary inline loads to fill the smallest
  // product arena. The branch at the end skips to the next block.
    constexpr std::size_t blocks = 240;
    constexpr std::size_t stride = 32;
    for (std::size_t index = 1; index <= blocks; ++index)
        fixture.code32(index * stride,
            {0xe591'0000U, 0xe591'0000U, 0xe591'0000U, 0xe591'0000U, 0xe591'0000U, 0xe591'0000U,
                0xe591'0000U, 0xeaff'ffffU});
    cpu = Fixture::task(false, stride);
    cpu.registers[1] = data_base;
    for (std::size_t index = 1; index <= blocks; ++index) {
        const auto step = fixture.run(cpu, 8);
        require(step.retired_instructions == 8 &&
                cpu.pc == aarch32::a32_key(code_base + (index + 1) * stride),
            "each A32 block retires before the next dispatch");
    }
    line = timing();
    require(value(line, "a32_stores_retried") > 0 && value(line, "a32_reset_ticks") > 0 &&
            value(line, "a32_retry_compile_ticks") > 0 && value(line, "a32_retry_store_ticks") > 0,
        "the minimum product arena fills, resets and retries");
    const auto parts = value(line, "a32_compile_ticks") + value(line, "a32_store_ticks") +
        value(line, "a32_reset_ticks") + value(line, "a32_retry_compile_ticks") +
        value(line, "a32_retry_store_ticks") + value(line, "a32_install_ticks");
    const auto outer = value(line, "a32_request_ticks");
    std::fprintf(stderr, "A32 executor: %llu retries, %llu ns outer, %llu ns parts\n",
        static_cast<unsigned long long>(value(line, "a32_stores_retried")),
        static_cast<unsigned long long>(outer), static_cast<unsigned long long>(parts));
    // The parts leave out the request's own clock reads, about 0.3 % of it, and an interrupt
    // that lands between two reads adds about 6 us, which is 1.3 % of a run this short. Three
    // percent holds both, and fails when the store part (5 % of the request) is left out.
    require(outer >= parts && (outer - parts) * 100 <= outer * 3,
        "A32 parts cover the request within three percent");
}

void v2_placement(Fixture& fixture) {
  // The v2 length finder gives every nonempty fetch at least one word.
  // Exercise the actual placement route with a legal terminating unit.
    fixture.code32(0, {0xd400'0001U}); // svc #0
    arm64::CpuState cpu{};
    cpu.pc = code_base;
    auto engine = Fixture::new_engine();
    uml::memory::StaticGuestMemory memory;
    const auto generation = fixture.generation();
    memory.prepare(generation, darwin_uml_static_vm_sequences(generation).mapping_changes);
    uml::cpu::ExecutionRequest request{.cpu = cpu,
        .memory = memory,
        .translated_memory = &memory,
        .generation = generation,
        .instruction_budget = 1};
    const auto before = timing();
    require(engine->run(request).reason == uml::cpu::ExitReason::system_call,
        "the SVC unit exits with a system call");
    const auto after = timing();
    require(value(after, "compiles_v2") == value(before, "compiles_v2") + 1, "one v2 compile");
    const auto delta = [&](const char* field) {
        return value(after, field) - value(before, field);
    };
    const auto length = delta("v2_length_ticks");
    const auto lower = delta("v2_lower_ticks");
    const auto store = delta("v2_store_ticks");
    const auto install = delta("v2_install_ticks");
    const auto outer = delta("compile_ticks_v2");
    // The parts are read off a 24 MHz counter, about 42 ns a tick, and the last of them
    // (the install of one word) takes less than a tick in about one run of twenty, so any
    // one part may read zero. The parts have to add up to some time that the outer timer
    // holds. Each is also held to the outer timer alone, as a counter that ran backwards
    // would give a part that wraps to a huge value.
    const auto parts = length + lower + store + install;
    require(length <= outer && lower <= outer && store <= outer && install <= outer && parts > 0 &&
            parts <= outer && delta("v2_reset_ticks") == 0,
        "v2 placement parts fit inside the outer timer");
    std::array<char, 8192> line{};
    const auto used = arm64::format_jit_measurement(line.data(), line.size(), "snap", 0, 0);
    require(used < line.size() && value(line.data(), "v2_declined") == 0 &&
            value(line.data(), "v2_units") == 1,
        "the SVC placed as one unit");
}

/* A reservation held: the unit is compiled under the outer timer, and the
 * unit tracked for the held reservation after it, with none. The instructions
 * of both are installed (v2_guest_instructions) and those of the first alone
 * were timed, which is what a rate of the outer timer divides by. */
void v2_tracked_install(Fixture& fixture) {
    constexpr std::size_t offset = 0x1f00;
    fixture.code32(offset,
        {0xf900'0023U,    // str x3, [x1]
            0xd400'0001U});  // svc #0
    arm64::CpuState cpu{};
    cpu.pc = code_base + offset;
    cpu.registers[1] = data_base;
    auto engine = Fixture::new_engine();
    uml::memory::StaticGuestMemory memory;
    const auto generation = fixture.generation();
    memory.prepare(generation, darwin_uml_static_vm_sequences(generation).mapping_changes);
    uml::cpu::ExecutionRequest request{.cpu = cpu,
        .memory = memory,
        .translated_memory = &memory,
        .generation = generation,
        .instruction_budget = 8};
    const auto before_time = timing();
    const auto before_census = census();
    arm64::CpuState holder{};
    require(arm64::begin_jit_reservation(holder), "a reservation to hold");
    const auto result = engine->run(request);
    arm64::end_jit_reservation(holder);
    require(result.reason == uml::cpu::ExitReason::system_call,
        "the stored word and the SVC exit with a system call");
    const auto after_time = timing();
    const auto after_census = census();
    const auto time_delta = [&](const char* field) {
        return value(after_time, field) - value(before_time, field);
    };
    const auto census_delta = [&](const char* field) {
        return value(after_census, field) - value(before_census, field);
    };
    require(census_delta("v2_units") == 2 && time_delta("compiles_v2") == 1,
        "the unit and its tracked unit were placed, one under the timer");
    require(time_delta("v2_guest_instructions") == 4 && time_delta("v2_timed_instructions") == 2,
        "the timed instructions are the first compile's alone");
    require(time_delta("compile_ticks_v2") > 0, "the timed compile has time");
}

} // namespace

int main() {
    const uml::testing::RuntimeTestRoute route;
    const auto budget = arm64::minimum_jit_cache_budget_per_executor();
    require(uml::cpu::set_translation_cache_budget(budget * 2, 2, budget),
        "minimum product cache budget");
    Fixture fixture{0x1a32'0000, 2};
    loop_and_retry(fixture);
    v2_placement(fixture);
    v2_tracked_install(fixture);
    a32_executor_counts_svc_and_fault_separately(fixture);
    std::puts("JIT measurement executor tests passed");
}
