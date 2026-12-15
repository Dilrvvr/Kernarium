// SPDX-License-Identifier: GPL-2.0-or-later
#include "jit_test_support.hpp"
#include "runtime_test_route.hpp"
#include "cpu/arm64/jit/jit_executor.hpp"
#include "cpu/arm64/jit/jit_test_api.hpp"
#include "platform/apple/host_features.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>

using namespace uml::emulator::tests;

extern "C" std::uint64_t
uml_arm64_jit_chain_abi_probe(void *context, std::uint64_t *observed);

namespace {

namespace arm64 = uml::cpu::arm64;
using uml::cpu::arm64::JitExecutor;
using uml::memory::StaticGuestMemory;
using Event = ::uml::cpu::EngineEvent;

constexpr std::uint32_t system_call = 0xd400'0001U;
struct Run final {
  Event event{};
  std::size_t executed{};
};

[[nodiscard]] Run run_block(JitExecutor &executor, StaticGuestMemory &memory,
                            unsigned long generation, arm64::CpuState &cpu) {
  std::size_t executed = 0;
  const auto event =
      executor.run_block(cpu, memory, generation, executed);
  return {event, executed};
}

struct AbiProbeContext final {
  JitExecutor *executor;
  StaticGuestMemory *memory;
  arm64::CpuState *cpu;
  unsigned long generation;
};

void host_callee_saved_registers_are_restored() {
  constexpr unsigned long generation = 8300;
  constexpr std::uint64_t base = 0xdc'0000;
  JitBacking backing{1};
  backing.put32(0, system_call);
  JitMapping mapping{generation, base, backing, 1};
  JitExecutor executor{arm64::JitExecutorOptions{},
                        arm64::JitExecutorDiagnosticsOptions{}};
  StaticGuestMemory memory;
  arm64::CpuState cpu{};
  cpu.pc = base;
  require(executor.begin_execution(generation, cpu.pc));

  AbiProbeContext context{&executor, &memory, &cpu, generation};
  std::array<std::uint64_t, 5> observed{};
  const auto packed =
      uml_arm64_jit_chain_abi_probe(&context, observed.data());
  require(static_cast<Event>(static_cast<std::uint32_t>(packed)) ==
          ::uml::cpu::EngineEvent::system_call);
  require((packed >> 32U) == 1);
  require(executor.cache_validation_diagnostics().v2_dispatches == 1);
  require(observed ==
          std::array<std::uint64_t, 5>{
              0x1919, 0x2020, 0x2121, 0x2222, 0x2323},
          "chain entry clobbered a caller's saved register");
  executor.end_execution();
}

} // namespace

extern "C" std::uint64_t
uml_arm64_jit_chain_abi_callback(void *opaque) {
  auto &context = *static_cast<AbiProbeContext *>(opaque);
  const auto run = run_block(*context.executor, *context.memory,
                             context.generation, *context.cpu);
  return static_cast<std::uint32_t>(run.event) |
         (static_cast<std::uint64_t>(run.executed) << 32U);
}

int main() {
  const uml::testing::RuntimeTestRoute runtime_route;
  require(jit_available() == 1);
  host_callee_saved_registers_are_restored();
  return 0;
}
