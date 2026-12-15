// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The guest SVCR mode joins every JIT translation key: the block cache, the
 * links and the indirect sites. These checks need no SME hardware: they
 * compile on an injected SME profile, and the runtime ones run only GPR code
 * in the SM=0/ZA=1 mode, which never puts the host in streaming mode.
 */
#include "arm64_jit_sme_test_support.hpp"
#include "arm64_jit_sme_translation_test_support.hpp"
#include "jit_test_support.hpp"
#include "runtime_test_route.hpp"
#include "cpu/arm64/detail/floating_exception.hpp"
#include "cpu/arm64/jit/jit_executor.hpp"
#include "cpu/arm64/jit/jit_runtime_contract.hpp"
#include "cpu/arm64/jit/jit_test_api.hpp"
#include "cpu/arm64/sme_profile.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <vector>

using namespace uml::emulator::tests;

namespace {

namespace arm64 = uml::cpu::arm64;
namespace jit_test = uml::cpu::arm64::jit::testing;
using arm64::JitExecutor;
using uml::memory::StaticGuestMemory;
using Event = ::uml::cpu::EngineEvent;

constexpr std::uint32_t system_call = 0xd400'0001U;
constexpr std::uint32_t add_x5_one = 0x9100'04a5U;
constexpr std::uint32_t add_x6_one = 0x9100'04c6U;

[[nodiscard]] constexpr std::uint32_t branch(std::int64_t words) noexcept {
  return 0x1400'0000U | (static_cast<std::uint32_t>(words) & 0x03ff'ffffU);
}

[[nodiscard]] constexpr std::uint32_t
branch_register(unsigned source) noexcept {
  return 0xd61f'0000U | ((source & 31U) << 5U);
}

/* The host's own profile with the SME profile tokens at the given SVL. It never
 * claims sme_hardware, so nothing reads the host's SVCR. */
[[nodiscard]] uml::cpu::HostCapabilities sme_host(unsigned svl = 64) {
  auto host = uml::cpu::host_capabilities();
  for (const auto feature :
       {uml::cpu::ArmFeature::sme, uml::cpu::ArmFeature::sme_f64f64,
        uml::cpu::ArmFeature::sme_i16i64})
    host.supported.set(static_cast<std::size_t>(feature));
  host.sme_svl_bytes = static_cast<std::uint16_t>(svl);
  return host;
}

struct SmeRun final {
  JitExecutor executor;
  StaticGuestMemory memory;
  arm64::SmeRegisterFile registers;
  arm64::CpuState cpu{};

  explicit SmeRun(unsigned svl = 64)
      : executor{arm64::JitExecutorOptions{
            .host_capabilities = sme_host(svl)}},
        registers{svl} {
    cpu.bind_sme_registers(registers);
  }

  void set_mode(std::uint8_t mode) {
    cpu.defer_sme_load(nullptr, mode, 0);
  }

  [[nodiscard]] std::size_t run(unsigned long generation, Event expected) {
    std::size_t executed = 0;
    require(executor.run_block(cpu, memory, generation, executed) ==
            expected);
    return executed;
  }
};

void v2_uses_the_guest_svl_for_arithmetic_in_both_nonstreaming_modes() {
  constexpr unsigned long generation = 9308;
  constexpr std::uint64_t base = 0xd7'0000;
  constexpr std::array program{
      0x04bf'5823U, // rdsvl x3, #1
      0x0424'5fe5U, // addsvl x5, x4, #-1
      0x0464'5846U, // addspl x6, x4, #2
      0x0420'e3e7U, // cntb x7 (non-streaming VL)
      system_call,
  };
  JitBacking backing{1};
  for (unsigned index = 0; index < program.size(); ++index)
    backing.put32(index * 4U, program[index]);
  JitMapping mapping{generation, base, backing, 1};
  SmeRun run{64U};
  require(run.executor.begin_execution(generation, base));
  const auto check_svl = [&](const arm64::SmeRegisterFile &registers) {
    run.cpu.bind_sme_registers(registers);
    const auto svl = registers.svl();
    for (const auto mode : {std::uint8_t{0}, arm64::svcr_za}) {
      run.set_mode(mode);
      run.cpu.pc = base;
      run.cpu.registers[4] = 1024;
      require(run.run(generation, Event::system_call) == program.size());
      require(run.cpu.registers[3] == svl &&
              run.cpu.registers[5] == 1024U - svl &&
              run.cpu.registers[6] == 1024U + svl / 4U &&
              run.cpu.registers[7] == 16U,
              "v2 used the wrong vector length for SME arithmetic");
    }
  };
  check_svl(run.registers);
  const auto cold = run.executor.cache_validation_diagnostics();
  require(cold.v2_units == 2 && cold.v2_dispatches == 2);
  for (const unsigned svl : {16U, 32U, 128U, 256U}) {
    arm64::SmeRegisterFile registers{svl};
    check_svl(registers);
  }
  run.cpu.bind_sme_registers(run.registers);
  const auto warm = run.executor.cache_validation_diagnostics();
  require(warm.v2_units == cold.v2_units && warm.v2_dispatches == 10,
          "changing the guest SVL did not reuse both cached translations");
  run.executor.end_execution();
}

void each_mode_has_its_own_translation() {
  constexpr unsigned long generation = 9301;
  constexpr std::uint64_t base = 0xd0'0000;
  JitBacking backing{1};
  backing.put32(0, add_x5_one);
  backing.put32(4, system_call);
  JitMapping mapping{generation, base, backing, 1};
  SmeRun run{};
  require(run.executor.begin_execution(generation, base));
  const auto translate = [&](std::uint8_t mode) {
    run.set_mode(mode);
    run.cpu.pc = base;
    require(run.run(generation, Event::system_call) == 2);
    const auto counts = run.executor.cache_validation_diagnostics();
    return counts.v2_units;
  };
  require(translate(0) == 1);
  require(translate(arm64::svcr_za) == 2, "SVCR modes shared one translation");
  require(translate(0) == 2);
  require(translate(arm64::svcr_za) == 2);
  require(run.cpu.registers[5] == 4);
  run.executor.end_execution();
}

void links_stay_within_their_mode() {
  constexpr unsigned long generation = 9302;
  constexpr std::uint64_t base = 0xd1'0000;
  JitBacking backing{1};
  backing.put32(0, add_x5_one);
  backing.put32(4, branch(2));
  backing.put32(12, add_x6_one);
  backing.put32(16, system_call);
  JitMapping mapping{generation, base, backing, 1};
  SmeRun run{};
  require(run.executor.begin_execution(generation, base));

  /* Build and activate both blocks in mode ZA, then chain them. */
  run.set_mode(arm64::svcr_za);
  run.cpu.pc = base;
  require(run.run(generation, Event::continued) == 2);
  require(run.cpu.pc == base + 12U);
  require(run.run(generation, Event::system_call) == 2);
  run.cpu.pc = base;
  require(run.run(generation, Event::system_call) == 4);

  /* Mode 0 must not chain into the mode-ZA successor. */
  run.set_mode(0);
  run.cpu.pc = base;
  require(run.run(generation, Event::continued) == 2);
  require(run.cpu.pc == base + 12U);
  run.executor.end_execution();
}

[[nodiscard]] std::uint64_t indirect_trains(SmeRun &run) {
  return run.executor.cache_validation_diagnostics().v2_indirect_trains;
}

void indirect_fallback_restores_the_plain_target() {
  constexpr unsigned long generation = 9303;
  constexpr std::uint64_t base = 0xd2'0000;
  JitBacking backing{1};
  backing.put32(0, add_x5_one);
  backing.put32(4, branch_register(7));
  JitMapping mapping{generation, base, backing, 1};
  SmeRun run{};
  require(run.executor.begin_execution(generation, base));
  run.set_mode(arm64::svcr_za);
  run.cpu.pc = base;
  run.cpu.registers[7] = base;
  /* The first run misses and records the site; the second trains it on
   * itself and loops until the fairness budget takes the fallback, which
   * must leave the target PC, not the target's key. */
  require(run.run(generation, Event::continued) == 2);
  require(run.cpu.pc == base);
  const auto executed = run.run(generation, Event::continued);
  require(executed > 2U);
  require(run.cpu.pc == base);
  require(indirect_trains(run) == 1);
  run.executor.end_execution();
}

void indirect_sites_train_only_their_mode() {
  constexpr unsigned long generation = 9304;
  constexpr std::uint64_t base = 0xd3'0000;
  JitBacking backing{1};
  backing.put32(0, add_x5_one);
  backing.put32(4, branch_register(7));
  backing.put32(12, add_x6_one);
  backing.put32(16, system_call);
  JitMapping mapping{generation, base, backing, 1};
  SmeRun run{};
  require(run.executor.begin_execution(generation, base));
  /* A mode-ZA site misses and records its target; the mode changes
   * before the target runs, so the mode-0 block must not train it. */
  run.set_mode(arm64::svcr_za);
  run.cpu.pc = base;
  run.cpu.registers[7] = base + 12U;
  require(run.run(generation, Event::continued) == 2);
  require(run.cpu.pc == base + 12U);
  run.set_mode(0);
  require(run.run(generation, Event::system_call) == 2);
  require(indirect_trains(run) == 0);
  /* In its own mode the same target trains the site. */
  run.set_mode(arm64::svcr_za);
  run.cpu.pc = base;
  require(run.run(generation, Event::continued) == 2);
  require(run.run(generation, Event::system_call) == 2);
  require(indirect_trains(run) == 1);
  run.executor.end_execution();
}

void za_only_fp_trap_runs_transactionally_in_v2() {
  constexpr unsigned long generation = 9306;
  constexpr std::uint64_t base = 0xd5'0000;
  constexpr std::uint32_t fdiv_d0_d1_d2 = 0x1e62'1820U;
  constexpr std::uint32_t divide_by_zero_enable = 1U << 9;
  constexpr std::uint32_t divide_by_zero = 1U << 1;
  JitBacking backing{1};
  backing.put32(0, fdiv_d0_d1_d2);
  JitMapping mapping{generation, base, backing, 1};
  SmeRun run{};
  require(run.executor.begin_execution(generation, base));
  run.set_mode(arm64::svcr_za);
  run.cpu.pc = base;
  run.cpu.access_fp_state();
  run.cpu.fpcr = divide_by_zero_enable;
  const double one = 1.0;
  std::memcpy(run.cpu.vectors[1].bytes.data(), &one, sizeof(one));
  const auto original = run.cpu.vectors[0].bytes;
  const auto original_fpsr = run.cpu.fpsr;
  require(run.run(generation, Event::floating_point_trap) == 0);
  require(run.cpu.pc == base && run.cpu.vectors[0].bytes == original);
  require(run.cpu.fpsr == original_fpsr);
  require(run.executor.floating_point_syndrome() ==
          arm64::detail::floating_exception_syndrome(divide_by_zero));
  require(run.cpu.svcr == arm64::svcr_za);
  const auto counts = run.executor.cache_validation_diagnostics();
  require(counts.v2_single_units == 1);
  run.executor.end_execution();
}

void v2_dispatches_both_vector_lengths_and_rejects_streaming_advsimd() {
  namespace sme = uml::emulator::tests::jit_sme;
  const auto &host = uml::cpu::host_capabilities();
  if (!arm64::implements_sme(host) || host.sme_svl_bytes != 64U) {
    std::puts("streaming mode sequence skipped: requires SME with SVL 64");
    return;
  }
  constexpr unsigned long generation = 9307;
  constexpr std::uint64_t base = 0xd6'0000;
  constexpr std::uint32_t cntb = 0x0420'e3e0U;
  constexpr std::uint32_t rdsvl_x3_one = 0x04bf'5823U;
  constexpr std::uint32_t st1_v0_x1 = 0x4c00'7020U;
  const std::array program{
      cntb | 4, sme::smstart_sm, cntb | 5, rdsvl_x3_one,
      sme::smstop_sm, sme::smstart_za, cntb | 6,
      sme::mrs_svcr(7), system_call, st1_v0_x1,
  };
  JitBacking backing{1};
  for (unsigned i = 0; i < program.size(); ++i)
    backing.put32(i * 4U, program[i]);
  JitMapping mapping{generation, base, backing, 1};
  SmeRun run{};
  require(run.executor.begin_execution(generation, base));
  auto image = std::vector<std::byte>(arm64::sme_storage_size(64));
  run.cpu.defer_sme_load(image.data(), 0, 0);
  run.cpu.pc = base;
  require(run.run(generation, Event::continued) == 2);
  require(run.run(generation, Event::continued) == 3);
  require(run.run(generation, Event::continued) == 1);
  require(run.run(generation, Event::system_call) == 3);
  require(run.cpu.registers[3] == 64 && run.cpu.registers[4] == 16 &&
          run.cpu.registers[5] == 64 && run.cpu.registers[6] == 16 &&
          run.cpu.registers[7] == arm64::svcr_za);
  run.set_mode(arm64::svcr_sm);
  const auto illegal_pc = base + 9U * 4U;
  run.cpu.pc = illegal_pc;
  require(run.run(generation, Event::illegal_instruction) == 0);
  require(run.cpu.pc == illegal_pc);
  run.executor.set_single_step(true);
  run.cpu.pc = base + 8U;
  require(run.run(generation, Event::continued) == 1);
  require(run.cpu.pc == base + 12U && run.cpu.registers[5] == 64);
  const auto counts = run.executor.cache_validation_diagnostics();
  require(counts.v2_dispatches == 6 && counts.v2_single_units == 1);
  run.executor.end_execution();
  std::puts("native streaming mode sequence: VL 16, SVL 64, AdvSIMD ST1 illegal");
}

} // namespace

int main() {
  const uml::testing::RuntimeTestRoute runtime_route;
  namespace translation = uml::emulator::tests::sme_translation_test;
  const auto bindings = std::filesystem::path{__FILE__}.parent_path() /
                        "a64_instruction_evidence_bindings.tsv";
  translation::scan_v2_streaming_units(bindings);
  translation::check_sm0_spill_builder_metadata();
  translation::check_v2_sme_control_forms();
  translation::check_streaming_fp_memory_classes();
  translation::check_v2_streaming_fp_capture(bindings);
  if (jit_available() != 1)
    return 0;
  each_mode_has_its_own_translation();
  links_stay_within_their_mode();
  indirect_fallback_restores_the_plain_target();
  indirect_sites_train_only_their_mode();
  za_only_fp_trap_runs_transactionally_in_v2();
  v2_uses_the_guest_svl_for_arithmetic_in_both_nonstreaming_modes();
  v2_dispatches_both_vector_lengths_and_rejects_streaming_advsimd();
  return 0;
}
