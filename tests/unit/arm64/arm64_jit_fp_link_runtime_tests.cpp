// SPDX-License-Identifier: GPL-2.0-or-later
#include "jit_test_support.hpp"
#include "runtime_test_route.hpp"
#include "platform/apple/host_features.hpp"
#include "cpu/arm64/jit/jit_executor.hpp"
#include "cpu/arm64/jit/jit_test_api.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

using namespace uml::emulator::tests;

namespace {

namespace arm64 = uml::cpu::arm64;
using uml::cpu::arm64::JitExecutor;
using uml::memory::StaticGuestMemory;
using Event = ::uml::cpu::EngineEvent;

constexpr std::uint32_t system_call = 0xd400'0001U;
constexpr std::uint32_t native_divide =
    0x1e22'1820U; // fdiv s0, s1, s2

[[nodiscard]] std::uint64_t native_fpcr() {
  std::uint64_t result{};
  __asm__ volatile("mrs %0, fpcr" : "=r"(result) : : "memory");
  return result;
}

[[nodiscard]] std::uint64_t native_fpsr() {
  std::uint64_t result{};
  __asm__ volatile("mrs %0, fpsr" : "=r"(result) : : "memory");
  return result;
}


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

void set_vector_lanes(arm64::VectorRegister &reg, std::uint32_t value) {
  const std::array lanes{value, value, value, value};
  std::memcpy(reg.bytes.data(), lanes.data(), sizeof(lanes));
}


void trap_mode_runs_a_deferred_atomic() {
  /* A native atomic leaves its sequence for the exclusive helper when its
   * address is misaligned, and FEAT_LSE2 lets that helper complete an access
   * within one 16-byte block. */
  if (!::uml::platform::apple::probed_host_capabilities().has(
          ::uml::cpu::ArmFeature::lse2))
    return;
  constexpr unsigned long generation = 8415;
  constexpr std::uint64_t base = 0x124'0000;
  constexpr auto page = DARWIN_UML_GUEST_PAGE_SIZE;
  constexpr std::uint32_t load_add = 0xf821'0002U; // ldadd x1, x2, [x0]
  JitBacking backing{2};
  backing.put32(0, load_add);
  backing.put32(4, load_add);
  backing.put64(page, 40);
  JitMapping mapping{generation, base, backing, 2};
  JitExecutor executor{uml::cpu::EngineConfiguration{}};
  StaticGuestMemory memory;
  arm64::CpuState cpu{};
  /*
   * An enabled trap runs each instruction as its own translation. A
   * misaligned address sends the native atomic to its exclusive helper,
   * which a block with a direct store defers until its store publication
   * has ended.
   */
  cpu.fpcr = 1U << 8U;
  cpu.registers[0] = base + page + 1;
  cpu.registers[1] = 2;
  cpu.pc = base;

  require(executor.begin_execution(generation, cpu.pc));
  auto run = run_block(executor, memory, generation, cpu);
  require(run.event == ::uml::cpu::EngineEvent::continued && run.executed == 1,
          "trapped deferred atomic did not retire once");
  require(cpu.pc == base + 4);
  /* The eight bytes from the second byte were zero. */
  require(cpu.registers[2] == 0);
  require(backing.get64(page) == 40 + (2U << 8U),
          "trapped deferred atomic did not update its misaligned bytes");

  /* Across a 16-byte block, so the alignment fault stands under LSE2. */
  cpu.registers[0] = base + page + 9;
  cpu.registers[2] = 0x1234U;
  run = run_block(executor, memory, generation, cpu);
  require(run.event == ::uml::cpu::EngineEvent::memory_fault && run.executed == 0);
  require(cpu.pc == base + 4);
  require(executor.fault_address() == base + page + 9);
  require(executor.fault_alignment());
  require(cpu.registers[2] == 0x1234U);
  require(backing.get64(page) == 40 + (2U << 8U));
  require(backing.get64(page + 8) == 0 && backing.get64(page + 16) == 0);
  executor.end_execution();
}

void ordered_loads_stay_native() {
  /* LDAR and LDAPR run as host load-acquires inside the block: the block
   * retires whole in one dispatch with the native FP environment still
   * active, and a load from an unmapped page faults precisely. */
  constexpr unsigned long generation = 8412;
  constexpr std::uint64_t base = 0x118'0000;
  constexpr auto page = DARWIN_UML_GUEST_PAGE_SIZE;
  constexpr std::uint64_t value = 0x8877'6655'4433'2211ULL;
  JitBacking backing{2};
  backing.put32(0, native_divide);
  backing.put32(4, 0x08df'fc85U); // ldarb w5, [x4]
  backing.put32(8, 0xc8df'fc83U); // ldar x3, [x4]
  const bool lrcpc = ::uml::platform::apple::probed_host_capabilities().has(
      ::uml::cpu::ArmFeature::lrcpc);
  // ldaprh w6, [x4], or a second ldar when the host lacks FEAT_LRCPC.
  backing.put32(12, lrcpc ? 0x78bf'c086U : 0x48df'fc86U);
  backing.put32(16, 0xc8df'fce7U); // ldar x7, [x7]
  backing.put32(20, system_call);
  backing.put64(page, value);
  JitMapping mapping{generation, base, backing, 2};
  JitExecutor executor{uml::cpu::EngineConfiguration{}};
  StaticGuestMemory memory;
  arm64::CpuState cpu{};
  constexpr std::uint32_t guest_fpcr = 1U << 24U;
  cpu.fpcr = guest_fpcr;
  set_vector_lanes(cpu.vectors[1], 0x3f80'0000U);
  set_vector_lanes(cpu.vectors[2], 0);
  cpu.registers[4] = base + page;
  cpu.registers[7] = base + page;
  cpu.pc = base;
  const auto host_fpcr = native_fpcr();
  const auto host_fpsr = native_fpsr();

  require(executor.begin_execution(generation, cpu.pc));
  auto run = run_block(executor, memory, generation, cpu);
  require(run.event == Event::system_call && run.executed == 6);
  require(cpu.registers[5] == (value & 0xffU) && cpu.registers[3] == value &&
          cpu.registers[6] == (value & 0xffffU) && cpu.registers[7] == value);
  require(cpu.gadget_fp_active);
  executor.end_execution();
  require(!cpu.gadget_fp_active);
  require(cpu.fpcr == guest_fpcr && (cpu.fpsr & 2U) != 0U,
          "ordered access lost the guest divide-by-zero status");
  require(native_fpcr() == host_fpcr && native_fpsr() == host_fpsr,
          "ordered access leaked the guest FP environment");

  cpu.pc = base + 4;
  cpu.registers[4] = base + 2U * page;
  cpu.registers[5] = 0;
  require(executor.begin_execution(generation, cpu.pc));
  run = run_block(executor, memory, generation, cpu);
  executor.end_execution();
  require(run.event == Event::memory_fault && run.executed == 0);
  require(cpu.pc == base + 4 && cpu.registers[5] == 0);
}

} // namespace

int main() {
  const uml::testing::RuntimeTestRoute runtime_route;
  require(jit_available() == 1);
  trap_mode_runs_a_deferred_atomic();
  ordered_loads_stay_native();
  return 0;
}
