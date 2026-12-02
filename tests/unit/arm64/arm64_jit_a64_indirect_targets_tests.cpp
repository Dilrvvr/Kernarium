// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The A64 indirect branches (RET, BR, BLR) look their target up in the
 * executor's table after the two cells of their site. These hold what that
 * lookup may and may not do: serve more targets than the cells hold without
 * leaving the chain, never serve a target of another address space or one a
 * code change retired, never serve a target translated for the other
 * top-byte-ignore setting, and leave an address that is not a word-aligned
 * address below 2^48 to the executor, where it faults as it always did.
 */
#include "jit_test_support.hpp"
#include "runtime_test_route.hpp"
#include "cpu/arm64/jit/jit_executor.hpp"
#include "cpu/arm64/jit/jit_runtime_contract.hpp"
#include "cpu/engine.hpp"
#include "cpu/engine_factory.hpp"
#include "uml_darwin_static_mmu.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <sys/mman.h>
#include <vector>

using namespace uml::emulator::tests;

namespace {

namespace arm64 = uml::cpu::arm64;
using uml::cpu::arm64::JitExecutor;
using uml::cpu::arm64::JitExecutorDiagnosticsOptions;
using uml::cpu::arm64::JitExecutorOptions;
using uml::memory::StaticGuestMemory;
using Event = ::uml::cpu::EngineEvent;

constexpr std::uint32_t system_call = 0xd400'0001U;
constexpr std::uint32_t ret = 0xd65f'03c0U;

[[nodiscard]] constexpr std::uint32_t add_x0(unsigned amount) noexcept {
  return 0x9100'0000U | (amount << 10U); // add x0, x0, #amount
}

[[nodiscard]] constexpr std::uint32_t branch_link(std::int64_t words) noexcept {
  return 0x9400'0000U | (static_cast<std::uint32_t>(words) & 0x03ff'ffffU);
}

[[nodiscard]] constexpr std::uint32_t branch_register(unsigned source) noexcept {
  return 0xd61f'0000U | ((source & 31U) << 5U);
}

[[nodiscard]] constexpr std::uint32_t call_register(unsigned source) noexcept {
  return 0xd63f'0000U | ((source & 31U) << 5U);
}

struct Result final {
  Event event{};
  unsigned calls{};
};

/* Runs from `cpu.pc` until the guest leaves the chain for good. */
[[nodiscard]] Result run_until_event(JitExecutor &executor,
                                     StaticGuestMemory &memory,
                                     unsigned long generation,
                                     arm64::CpuState &cpu) {
  require(executor.begin_execution(generation, cpu.pc));
  Result result{};
  std::size_t executed = 0;
  do {
    result.event = executor.run_block(cpu, memory, generation, executed);
    require(++result.calls < 256U);
  } while (result.event == Event::continued);
  executor.end_execution();
  return result;
}

/* N call sites of one function: the function's RET has N different targets,
 * more than its site's two cells hold. Once the table has them a whole round
 * is one call into the executor and no site misses. */
void many_return_targets_stay_in_the_chain(unsigned long generation,
                                           std::uint64_t base, bool tbi,
                                           bool call_through_register) {
  constexpr unsigned sites = 8;
  const std::int64_t function = sites + 1;
  JitBacking backing{1};
  for (unsigned i = 0; i < sites; ++i)
    backing.put32(i * 4U, call_through_register
                              ? call_register(1)
                              : branch_link(function - static_cast<int>(i)));
  backing.put32(sites * 4U, system_call);
  backing.put32(function * 4U, add_x0(1));
  backing.put32((function + 1) * 4U, ret);
  JitMapping mapping{generation, base, backing, 1};

  JitExecutor executor{legacy_jit_backend(), JitExecutorDiagnosticsOptions{}};
  StaticGuestMemory memory;
  arm64::CpuState cpu{};
  cpu.tbi_enabled = tbi;
  std::uint64_t misses_after_warm_up = 0;
  for (unsigned round = 0; round < 12; ++round) {
    cpu.pc = base;
    cpu.registers[0] = 0;
    cpu.registers[1] = base + function * 4U;
    const auto result = run_until_event(executor, memory, generation, cpu);
    require(result.event == Event::system_call);
    require(cpu.registers[0] == sites);
    if (round == 3)
      misses_after_warm_up = executor.indirect_link_diagnostics().misses;
    if (round > 3) {
      require(result.calls == 1U);
      require(executor.indirect_link_diagnostics().misses ==
              misses_after_warm_up);
    }
  }
}

/* One executor serves many address spaces in turn, and the same PC in two
 * of them is two translations: each run must see its own function, however
 * its call sites' targets sit in the table. */
void targets_are_per_address_space(bool tbi) {
  constexpr std::uint64_t base = 0x00f0'0000U;
  const unsigned long first = tbi ? 0x1a64'0c32UL : 0x1a64'0c30UL;
  const unsigned long second = first + 1U;
  constexpr unsigned sites = 5;
  const auto program = [&](unsigned amount, JitBacking &backing) {
    for (unsigned i = 0; i < sites; ++i)
      backing.put32(i * 4U, branch_link((sites + 1) - static_cast<int>(i)));
    backing.put32(sites * 4U, system_call);
    backing.put32((sites + 1) * 4U, add_x0(amount));
    backing.put32((sites + 2) * 4U, ret);
  };
  JitBacking backing_one{1}, backing_hundred{1};
  program(1, backing_one);
  program(100, backing_hundred);
  JitMapping mapping_one{first, base, backing_one, 1};
  JitMapping mapping_hundred{second, base, backing_hundred, 1};
  JitExecutor executor{legacy_jit_backend()};
  StaticGuestMemory memory;
  arm64::CpuState cpu_one{}, cpu_hundred{};
  cpu_one.tbi_enabled = tbi;
  cpu_hundred.tbi_enabled = tbi;
  for (unsigned round = 0; round < 12; ++round) {
    for (const bool use_first : {true, false}) {
      auto &cpu = use_first ? cpu_one : cpu_hundred;
      const auto generation = use_first ? first : second;
      cpu.pc = base;
      const auto before = cpu.registers[0];
      const auto result = run_until_event(executor, memory, generation, cpu);
      require(result.event == Event::system_call);
      require(cpu.registers[0] - before == sites * (use_first ? 1U : 100U));
    }
  }
}

/* A register branch site trained on three targets (its cells hold two): the
 * table serves the first. Then targets no table entry may serve run as they
 * would without a table. */
struct BranchSite final {
  static constexpr std::uint64_t entry = 0x40;
  static constexpr unsigned targets = 3;
  JitBacking backing{1};
  std::uint64_t base;
  explicit BranchSite(std::uint64_t at) : base(at) {
    backing.put32(0, branch_register(1));
    for (unsigned i = 0; i < targets; ++i) {
      backing.put32(entry + 16U * i, add_x0(7 + i));
      backing.put32(entry + 16U * i + 4U, system_call);
    }
  }
  [[nodiscard]] std::uint64_t target(unsigned i) const {
    return base + entry + 16U * i;
  }
};

void run_site(JitExecutor &executor, StaticGuestMemory &memory,
              unsigned long generation, arm64::CpuState &cpu,
              std::uint64_t base, std::uint64_t target, Event expected,
              std::uint64_t added) {
  cpu.pc = base;
  cpu.registers[0] = 0;
  cpu.registers[1] = target;
  const auto result = run_until_event(executor, memory, generation, cpu);
  if (result.event != expected || cpu.registers[0] != added)
    std::fprintf(stderr,
                 "target %#llx: event %d (expected %d), x0 %#llx "
                 "(expected %#llx)\n",
                 static_cast<unsigned long long>(target),
                 static_cast<int>(result.event), static_cast<int>(expected),
                 static_cast<unsigned long long>(cpu.registers[0]),
                 static_cast<unsigned long long>(added));
  require(result.event == expected);
  require(cpu.registers[0] == added);
}

/* One guest entry through the production engine, as the runtime makes it: the
 * exit it reports, and the CPU state the exit leaves. */
[[nodiscard]] ::uml::cpu::ExecutionResult
enter(::uml::cpu::CpuEngine &engine, StaticGuestMemory &memory,
      unsigned long generation, arm64::CpuState &cpu) {
  ::uml::cpu::ExecutionRequest request{
      .cpu = cpu,
      .memory = memory,
      .translated_memory = &memory,
      .generation = generation,
      .instruction_budget = 64,
  };
  return engine.run(request);
}

void branch_to(::uml::cpu::CpuEngine &engine, StaticGuestMemory &memory,
               unsigned long generation, arm64::CpuState &cpu,
               std::uint64_t base, std::uint64_t target,
               ::uml::cpu::ExitReason expected_reason,
               std::uint64_t added) {
  cpu.pc = base;
  cpu.registers[0] = 0;
  cpu.registers[1] = target;
  const auto result = enter(engine, memory, generation, cpu);
  if (result.reason != expected_reason || cpu.registers[0] != added)
    std::fprintf(stderr,
                 "target %#llx: exit %d (expected %d), x0 %#llx "
                 "(expected %#llx)\n",
                 static_cast<unsigned long long>(target),
                 static_cast<int>(result.reason),
                 static_cast<int>(expected_reason),
                 static_cast<unsigned long long>(cpu.registers[0]),
                 static_cast<unsigned long long>(added));
  require(result.reason == expected_reason);
  require(cpu.registers[0] == added);
}

/* A target the branch must not reach any translation through: the guest
 * leaves at the branch, which retired, with the exit a fetch from that address
 * gives, at that address, and none of the code it was trained on ran. */
void refused_target(::uml::cpu::CpuEngine &engine, StaticGuestMemory &memory,
                    unsigned long generation, arm64::CpuState &cpu,
                    std::uint64_t base, std::uint64_t target) {
  const auto reason = (target & 3U) != 0U
                          ? ::uml::cpu::ExitReason::pc_alignment
                          : ::uml::cpu::ExitReason::memory_fault;
  cpu.pc = base;
  cpu.registers[0] = 0;
  cpu.registers[1] = target;
  const auto result = enter(engine, memory, generation, cpu);
  if (result.reason != reason || result.retired_instructions != 1U ||
      cpu.pc != target || result.fault.address != target ||
      cpu.registers[0] != 0)
    std::fprintf(stderr,
                 "target %#llx: exit %d (expected %d), retired %zu, pc %#llx, "
                 "fault %#llx, x0 %#llx\n",
                 static_cast<unsigned long long>(target),
                 static_cast<int>(result.reason), static_cast<int>(reason),
                 static_cast<std::size_t>(result.retired_instructions),
                 static_cast<unsigned long long>(cpu.pc),
                 static_cast<unsigned long long>(result.fault.address),
                 static_cast<unsigned long long>(cpu.registers[0]));
  require(result.reason == reason);
  require(result.retired_instructions == 1U);
  require(cpu.pc == target);
  require(result.fault.address == target);
  require(result.fault.access == ::uml::memory::MemoryAccess::execute);
  require(cpu.registers[0] == 0);
}

void trained_site(unsigned long generation, std::uint64_t base, bool tbi) {
  BranchSite site{base};
  JitMapping mapping{generation, base, site.backing, 1,
                     PROT_READ | PROT_EXEC};
  StaticGuestMemory memory;
  memory.set_generation(generation);
  auto engine = ::uml::cpu::make_cpu_engine(::uml::cpu::EngineKind::jit, legacy_jit_backend());
  require(engine != nullptr &&
          engine->kind() == ::uml::cpu::EngineKind::jit);
  arm64::CpuState cpu{};
  cpu.tbi_enabled = tbi;
  for (unsigned round = 0; round < 6; ++round)
    for (unsigned i = 0; i < BranchSite::targets; ++i)
      branch_to(*engine, memory, generation, cpu, base, site.target(i),
                ::uml::cpu::ExitReason::system_call, 7U + i);

  const auto first = site.target(0);
  /* A word-misaligned target is not the aligned target's code. */
  refused_target(*engine, memory, generation, cpu, base, first + 1U);
  refused_target(*engine, memory, generation, cpu, base, first + 2U);
  /* Neither is a target with a bit set that a table key adds to its PC, nor
   * one with any bit of an address above 2^48. */
  for (const unsigned bit : {48U, 56U, 61U, 62U, 63U})
    refused_target(*engine, memory, generation, cpu, base,
                   first | (std::uint64_t{1} << bit));
  /* A null function pointer, for which an empty entry must not match. */
  refused_target(*engine, memory, generation, cpu, base, 0);
  /* The target is still served. */
  branch_to(*engine, memory, generation, cpu, base, first,
            ::uml::cpu::ExitReason::system_call, 7U);
}

/* The key a target is found under carries top-byte ignore, which selects
 * another translation of the same code. One address space on one executor
 * runs a site's targets with it on, each loading through a tagged pointer, so
 * that the table holds them translated for it; then with it off, when the
 * same branches must not be served from those entries: the tagged load faults
 * where the guest runs it. Then on again, which the entries still serve. */
void tbi_is_part_of_the_target_key(unsigned long generation,
                                   std::uint64_t base) {
  constexpr auto page = DARWIN_UML_GUEST_PAGE_SIZE;
  constexpr std::uint32_t load = 0xf940'0062U; // ldr x2, [x3]
  constexpr std::uint64_t value = 0x1122'3344'5566'7788ULL;
  JitBacking backing{2};
  backing.put32(0, branch_register(1));
  for (unsigned i = 0; i < BranchSite::targets; ++i) {
    backing.put32(BranchSite::entry + 16U * i, load);
    backing.put32(BranchSite::entry + 16U * i + 4U, system_call);
  }
  backing.put64(page, value);
  JitMapping mapping{generation, base, backing, 2};
  JitExecutor executor{legacy_jit_backend()};
  StaticGuestMemory memory;
  arm64::CpuState cpu{};
  const auto run = [&](bool tbi, unsigned i) {
    cpu.tbi_enabled = tbi;
    cpu.pc = base;
    cpu.registers[1] = base + BranchSite::entry + 16U * i;
    cpu.registers[2] = 0;
    cpu.registers[3] = (base + page) | (std::uint64_t{0x5a} << 56U);
    return run_until_event(executor, memory, generation, cpu).event;
  };
  for (unsigned round = 0; round < 6; ++round)
    for (unsigned i = 0; i < BranchSite::targets; ++i) {
      require(run(true, i) == Event::system_call);
      require(cpu.registers[2] == value);
    }
  for (unsigned round = 0; round < 3; ++round)
    for (unsigned i = 0; i < BranchSite::targets; ++i) {
      require(run(false, i) == Event::memory_fault);
      require(cpu.registers[2] == 0);
      require(cpu.pc == base + BranchSite::entry + 16U * i);
    }
  for (unsigned i = 0; i < BranchSite::targets; ++i) {
    require(run(true, i) == Event::system_call);
    require(cpu.registers[2] == value);
  }
}

/* A code change that retires a target's translation must retire its entry:
 * the next branch to it runs the new code. */
void code_change_retires_targets(unsigned long generation, std::uint64_t base) {
  BranchSite site{base};
  JitMapping mapping{generation, base, site.backing, 1};
  JitExecutor executor{legacy_jit_backend()};
  StaticGuestMemory memory;
  arm64::CpuState cpu{};
  for (unsigned round = 0; round < 6; ++round)
    for (unsigned i = 0; i < BranchSite::targets; ++i)
      run_site(executor, memory, generation, cpu, base, site.target(i),
               Event::system_call, 7U + i);
  site.backing.put32(BranchSite::entry, add_x0(40));
  darwin_uml_static_vm_invalidate_code(site.target(0));
  for (unsigned round = 0; round < 3; ++round) {
    run_site(executor, memory, generation, cpu, base, site.target(0),
             Event::system_call, 40U);
    for (unsigned i = 1; i < BranchSite::targets; ++i)
      run_site(executor, memory, generation, cpu, base, site.target(i),
               Event::system_call, 7U + i);
  }
}

/* A site with as many targets as its cells hold stays on the cells: the
 * table behind them is for the sites that outgrow them. A loop of calls
 * through a pointer table that alternates `targets` functions, each ending in
 * a RET of its own to the one return address, trains every site on every
 * target it sees once and then never misses. A site that got its target from
 * an entry another site made would never miss at it, so never train, and pay
 * for the table at every branch: the trains say it did not. */
void few_targets_stay_on_the_cells(unsigned long generation, unsigned targets,
                                   bool tbi) {
  constexpr std::uint64_t base = 0x0130'0000U;
  constexpr auto page = DARWIN_UML_GUEST_PAGE_SIZE;
  JitBacking backing{2};
  backing.put32(0, 0x9240'0029U | (targets == 4U ? 0x400U : 0U)); // and x9, x1, #(targets > 1)
  backing.put32(4, 0xf869'7848U);                        // ldr x8, [x2, x9, lsl #3]
  backing.put32(8, call_register(8));
  backing.put32(12, 0x9100'0421U);                       // add x1, x1, #1
  backing.put32(16, 0xf100'0463U);                       // subs x3, x3, #1
  backing.put32(20, 0x54ff'ff61U);                       // b.ne pc - 20
  backing.put32(24, system_call);
  for (unsigned i = 0; i < 8; ++i) {
    const unsigned function = i % targets;
    backing.put32(32 + 8U * i, add_x0(function + 1U));
    backing.put32(36 + 8U * i, ret);
    backing.put64(page + 8U * i, base + 32U + 8U * function);
  }
  JitMapping mapping{generation, base, backing, 2};
  JitExecutor executor{legacy_jit_backend(), JitExecutorDiagnosticsOptions{}};
  StaticGuestMemory memory;
  arm64::CpuState cpu{};
  cpu.tbi_enabled = tbi;
  std::uint64_t warm_misses = 0;
  for (unsigned round = 0; round < 8; ++round) {
    cpu.pc = base;
    cpu.registers[0] = 0;
    cpu.registers[1] = 0;
    cpu.registers[2] = base + page;
    cpu.registers[3] = 64;
    const auto result = run_until_event(executor, memory, generation, cpu);
    require(result.event == Event::system_call);
    if (round == 3)
      warm_misses = executor.indirect_link_diagnostics().misses;
    if (round > 3) {
      require(result.calls == 1U);
      require(executor.indirect_link_diagnostics().misses == warm_misses);
    }
  }
  /* The call site trains on each target and each function's RET on the one
   * return address. */
  require(executor.indirect_link_diagnostics().trains == 2U * targets);
}

} // namespace

int main() {
  const uml::testing::RuntimeTestRoute runtime_route;
  for (const bool tbi : {false, true}) {
    for (const bool through_register : {false, true})
      many_return_targets_stay_in_the_chain(
          0x1a64'0c10UL + (tbi ? 2U : 0U) + (through_register ? 1U : 0U),
          0x0100'0000U, tbi, through_register);
    targets_are_per_address_space(tbi);
    trained_site(0x1a64'0c20UL + (tbi ? 1U : 0U), 0x0110'0000U, tbi);
  }
  code_change_retires_targets(0x1a64'0c40UL, 0x0120'0000U);
  tbi_is_part_of_the_target_key(0x1a64'0c60UL, 0x0140'0000U);
  for (const bool tbi : {false, true})
    for (const unsigned targets : {1U, 2U})
      few_targets_stay_on_the_cells(0x1a64'0c50UL + 2U * targets +
                                        (tbi ? 1U : 0U),
                                    targets, tbi);
  return 0;
}
