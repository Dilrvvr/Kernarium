// SPDX-License-Identifier: GPL-2.0-or-later
/* The AArch32 exclusives on the JIT: the fused LL/SC runs (a load-exclusive,
 * register arithmetic and a store-exclusive become one host pair), the same
 * instructions through the slow helper, and the monitor rules between them.
 * The compare-and-swap idiom, fault and alignment exits, two threads counting
 * exactly and an ordinary store beating a reservation are covered too. The
 * fused loop must make no helper call, also with a compare and conditional
 * branch or a CBNZ between the load and the store (A32 and T32). A branch out
 * of a fused run that is taken, or a store whose condition fails, discards the
 * run and executes the load-exclusive again semantically, so a loop whose other
 * path reaches a store-exclusive without a new load still ends. */
#include "arm64_exclusive_retry.hpp"
#include "arm64_jit_a32_test_support.hpp"
#include "runtime_test_route.hpp"
#include "watchdog.hpp"

#include "cpu/arm64/aarch32/semantics_exit_counters.hpp"
#include "cpu/arm64/jit/jit_cache_geometry.hpp"
#include "cpu/arm64/jit/jit_exclusive_run.hpp"
#include "cpu/arm64/jit/jit_publication.hpp"
#include "cpu/arm64/jit/jit_executor.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <map>
#include <optional>
#include <pthread.h>
#include <span>
#include <thread>
#include <utility>
#include <vector>

using namespace uml::emulator::tests;
using namespace uml::emulator::tests::a32;
using ::uml::cpu::ExitReason;

namespace {

/* A thread with the stack of a vCPU: the executor keeps its fetch and
 * translation buffers on the stack. */
class BigThread final {
public:
  explicit BigThread(std::function<void()> body) : body_{std::move(body)} {
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, 8U << 20);
    require(pthread_create(&thread_, &attributes, &BigThread::entry, this) == 0);
    pthread_attr_destroy(&attributes);
  }
  void join() { require(pthread_join(thread_, nullptr) == 0); }

private:
  static void *entry(void *self) {
    static_cast<BigThread *>(self)->body_();
    return nullptr;
  }
  std::function<void()> body_;
  pthread_t thread_{};
};

/* B<cond> from the word at `from` to the word at `to`. */
constexpr std::uint32_t arm_branch(unsigned cond, int from, int to) {
  return cond << 28 | 0x0a00'0000U |
         (static_cast<std::uint32_t>(to - from - 2) & 0x00ff'ffffU);
}
/* B<cond>.N from the halfword at `from` to the halfword at `to`. */
constexpr std::uint16_t thumb_branch(unsigned cond, int from, int to) {
  return static_cast<std::uint16_t>(
      0xd000U | cond << 8 | (static_cast<std::uint32_t>(to - from - 2) & 0xffU));
}

constexpr unsigned ne = 1, eq = 0;
constexpr std::uint32_t arm_svc = 0xef00'0000U;
constexpr std::uint32_t arm_ldrex_r2 = 0xe190'2f9fU;   // ldrex r2, [r0]
constexpr std::uint32_t arm_add_r2_1 = 0xe282'2001U;   // add r2, r2, #1
constexpr std::uint32_t arm_strex_r3_r2 = 0xe180'3f92U; // strex r3, r2, [r0]
constexpr std::uint32_t arm_cmp_r3_0 = 0xe353'0000U;   // cmp r3, #0

/* The shape of a fused run: the number of guest instructions the first block
 * holds. */
std::size_t block_instructions(Fixture &fixture, std::size_t offset,
                               std::size_t words, bool thumb) {
  std::vector<std::byte> bytes(words * (thumb ? 2 : 4));
  fixture.read_code(offset, bytes);
  const auto compiled = ::uml::cpu::arm64::jit::testing::compile_a32_block(
      thumb ? key::t32_key(code_base + static_cast<std::uint32_t>(offset))
            : key::a32_key(code_base + static_cast<std::uint32_t>(offset)),
      bytes);
  return compiled.code.guest_instructions;
}

void atomic_add_loop_fuses_and_counts(unsigned long generation) {
  Fixture fixture{generation};
  // r4 iterations of: ldrex/add/strex/cmp/bne, then the counter.
  fixture.code32(0, {0xe3a0'4ffaU, // mov r4, #1000
                     arm_ldrex_r2, arm_add_r2_1, arm_strex_r3_r2, arm_cmp_r3_0,
                     arm_branch(ne, 5, 1), // bne to the ldrex
                     0xe254'4001U,         // subs r4, r4, #1
                     arm_branch(ne, 7, 1), arm_svc});
  fixture.data32(0, 5);
  auto cpu = Fixture::task(false);
  cpu.registers[0] = data_base;
  ::uml::cpu::arm64::aarch32::reset_a32_library_exits();
  ::uml::cpu::arm64::aarch32::count_a32_library_exits(true);
  const auto result = fixture.run(cpu, 1u << 20);
  ::uml::cpu::arm64::aarch32::count_a32_library_exits(false);
  require(result.reason == ExitReason::system_call);
  // The fused pair never reaches the helper.
  require(::uml::cpu::arm64::aarch32::a32_library_exit_total() == 0);
  require(fixture.read32(0) == 1005);
  require(cpu.registers[2] == 1005);
  require(cpu.registers[3] == 0);
  require(cpu.registers[4] == 0);
  // From the load-exclusive: the whole run, the compare and the branch.
  require(block_instructions(fixture, 4, 5, false) == 5);
}

void conditional_store_compare_and_swap(unsigned long generation) {
  Fixture fixture{generation};
  // 1: ldrex r3,[r0]; cmp r3,r1; strexeq r12,r2,[r0]; cmpeq r12,#1; beq 1b
  fixture.code32(0, {0xe190'3f9fU, 0xe153'0001U, 0x0180'cf92U, 0x035c'0001U,
                     arm_branch(eq, 4, 0), arm_svc});
  fixture.data32(0, 77);
  for (const bool match : {true, false}) {
    auto cpu = Fixture::task(false);
    cpu.registers[0] = data_base;
    cpu.registers[1] = match ? 77 : 78; // the value the guest expects
    cpu.registers[2] = 99;
    cpu.registers[12] = 0xdead;
    fixture.data32(0, 77);
    const auto result = fixture.run(cpu);
    require(result.reason == ExitReason::system_call);
    require(cpu.registers[3] == 77);
    if (match) {
      require(fixture.read32(0) == 99);
      require(cpu.registers[12] == 0);
    } else {
      require(fixture.read32(0) == 77);
      require(cpu.registers[12] == 0xdead); // the store did not execute
    }
  }
  require(block_instructions(fixture, 0, 5, false) == 5);
}

void thumb_fused_add(unsigned long generation) {
  Fixture fixture{generation};
  // ldrex r2,[r0]; add r2,r1; strex r3,r2,[r0]; cmp r3,#0; bne.n 1b; svc
  fixture.code16(0, {0xe850, 0x2f00, 0x440a, 0xe840, 0x2300, 0x2b00,
                     thumb_branch(ne, 6, 0), 0xdf00});
  fixture.data32(0, 40);
  auto cpu = Fixture::task(true);
  cpu.registers[0] = data_base;
  cpu.registers[1] = 2;
  const auto result = fixture.run(cpu);
  require(result.reason == ExitReason::system_call);
  require(fixture.read32(0) == 42);
  require(cpu.registers[2] == 42 && cpu.registers[3] == 0);
  require(block_instructions(fixture, 0, 8, true) == 5);
}

/* A branch out of the run: LDREX, a compare or CBNZ, a conditional branch to
 * the exit, then the STREX. The run is one fused block. When the store runs
 * there is no helper exit; when the branch is taken (or the store's condition
 * fails) the run is discarded and the LDREX executes again through the one
 * helper exit, whose reservation is still armed at the SVC. */
void branch_out_of_the_run(unsigned long generation) {
  const auto arm = [&](Fixture &fixture, unsigned mode) {
    // mode 0: ldrex r3; cmp r3,r1; bne out; strex r12,r2; cmp r12,#0; bne 0.
    // mode 1: ldr r6,[r0]; cmp r5,#0 in the previous block; ldrex r2;
    //         bne out; strex r3,r1; cmp r3,#0; bne the compare.
    // mode 2: cmp r5,#0; ldrex r2; strexeq r3,r1; cmpeq r3,#1; beq the
    // compare. A first store to a page may fail, as any may.
    if (mode == 2)
      fixture.code32(0, {0xe590'6000U, 0xe355'0000U, 0xe190'2f9fU,
                         0x0180'3f91U, 0x0353'0001U, arm_branch(eq, 5, 1),
                         arm_svc});
    else if (mode == 0)
      fixture.code32(0, {0xe190'3f9fU, 0xe153'0001U, arm_branch(ne, 2, 6),
                         0xe180'cf92U, 0xe35c'0000U, arm_branch(ne, 5, 0),
                         arm_svc});
    else
      fixture.code32(0, {0xe590'6000U, 0xe355'0000U, 0xe190'2f9fU,
                         arm_branch(ne, 3, 7), 0xe180'3f91U, arm_cmp_r3_0,
                         arm_branch(ne, 6, 1), arm_svc});
  };
  for (const unsigned mode : {0U, 1U, 2U}) {
    for (const bool stays : {false, true}) {
      Fixture fixture{generation + mode};
      arm(fixture, mode);
      fixture.data32(0, 77);
      auto cpu = Fixture::task(false);
      cpu.registers[0] = data_base;
      cpu.registers[1] = mode == 0 ? (stays ? 78 : 77) : 99;
      cpu.registers[2] = 99;
      cpu.registers[5] = stays ? 1 : 0;
      cpu.registers[12] = 0xdead;
      cpu.registers[3] = 0xbeef;
      cpu.exclusive_size = 4;
      ::uml::cpu::arm64::aarch32::reset_a32_library_exits();
      ::uml::cpu::arm64::aarch32::count_a32_library_exits(true);
      const auto result = fixture.run(cpu);
      ::uml::cpu::arm64::aarch32::count_a32_library_exits(false);
      require(result.reason == ExitReason::system_call);
      if (stays) {
        // The deferred LDREX is the only helper exit; the compare, the branch
        // and a condition-failed STREX run inline.
        require(::uml::cpu::arm64::aarch32::a32_library_exit_total() == 1);
        require(cpu.exclusive_size == 4);
        require(cpu.exclusive_address == data_base);
        require(cpu.exclusive_value == 77);
      } else {
        require(::uml::cpu::arm64::aarch32::a32_library_exit_total() == 0);
        require(cpu.exclusive_size == 0);
      }
      if (mode == 0) {
        require(cpu.registers[3] == 77);
        require(fixture.read32(0) == (stays ? 77U : 99U));
        require(cpu.registers[12] == (stays ? 0xdeadU : 0U));
      } else {
        require(cpu.registers[2] == 77);
        require(fixture.read32(0) == (stays ? 77U : 99U));
        require(cpu.registers[3] == (stays ? 0xbeefU : 0U));
      }
    }
  }
  Fixture fixture{generation + 3};
  arm(fixture, 0);
  require(block_instructions(fixture, 0, 7, false) == 6);
}

void thumb_branch_out_of_the_run(unsigned long generation) {
  // 1: ldrex r2,[r0]; cmp r2,r1; bne.n 2f; strex r3,r4,[r0]; cmp r3,#0;
  // bne.n 1b; 2: svc
  // 1: ldrex r2,[r0]; cbnz r2,2f; strex r3,r1,[r0]; cmp r3,#0; bne.n 1b;
  // 2: svc
  for (const unsigned form : {0U, 1U}) {
    for (const bool stays : {false, true}) {
      Fixture fixture{generation + form};
      if (form == 0)
        fixture.code16(0, {0xe850, 0x2f00, 0x428a, thumb_branch(ne, 3, 8),
                           0xe840, 0x4300, 0x2b00, thumb_branch(ne, 7, 0),
                           0xdf00});
      else
        fixture.code16(0, {0xe850, 0x2f00, 0xb91a, 0xe840, 0x1300, 0x2b00,
                           thumb_branch(ne, 6, 0), 0xdf00});
      fixture.data32(0, form == 0 ? 55 : (stays ? 3 : 0));
      auto cpu = Fixture::task(true);
      cpu.registers[0] = data_base;
      cpu.registers[1] = form == 0 ? (stays ? 56 : 55) : 21;
      cpu.registers[4] = 21;
      cpu.registers[3] = 0xbeef;
      cpu.exclusive_size = 4;
      ::uml::cpu::arm64::aarch32::reset_a32_library_exits();
      ::uml::cpu::arm64::aarch32::count_a32_library_exits(true);
      const auto result = fixture.run(cpu);
      ::uml::cpu::arm64::aarch32::count_a32_library_exits(false);
      require(result.reason == ExitReason::system_call);
      if (stays) {
        require(::uml::cpu::arm64::aarch32::a32_library_exit_total() == 1);
        require(cpu.exclusive_size == 4);
        require(cpu.exclusive_address == data_base);
        require(cpu.exclusive_value == (form == 0 ? 55U : 3U));
      } else {
        require(::uml::cpu::arm64::aarch32::a32_library_exit_total() == 0);
        require(cpu.exclusive_size == 0);
      }
      require(cpu.registers[2] == (form == 0 ? 55U : (stays ? 3U : 0U)));
      if (stays) {
        require(fixture.read32(0) == (form == 0 ? 55U : 3U));
        require(cpu.registers[3] == 0xbeefU);
      } else {
        require(fixture.read32(0) == 21U);
        require(cpu.registers[3] == 0U);
      }
    }
  }
  Fixture fixture{generation + 2};
  fixture.code16(0, {0xe850, 0x2f00, 0x428a, thumb_branch(ne, 3, 8), 0xe840,
                     0x4300, 0x2b00, thumb_branch(ne, 7, 0), 0xdf00});
  require(block_instructions(fixture, 0, 9, true) == 6);
}

/* The compare-and-swap loop unoptimized Clang emits, with CMP (register) T2
 * of two low registers (0x4508, cmp r0,r1): UNPREDICTABLE in the XML, and
 * executed as the compare.
 *   add.w r12,r1,r0 ; 1: ldrex r0,[r3] ; cmp r0,r1 ; bne.n 2f ;
 *   strex r2,r12,[r3] ; cmp r2,#0 ; bne.n 1b ; 2: svc
 * Entered at the start and at the retry target, whose block is the fused
 * run. */
void thumb_compare_of_two_low_registers(unsigned long generation) {
  const auto arm = [](Fixture &fixture) {
    fixture.code16(0, {0xeb01, 0x0c00, 0xe853, 0x0f00, 0x4508,
                       thumb_branch(ne, 5, 10), 0xe843, 0xc200, 0x2a00,
                       thumb_branch(ne, 9, 2), 0xdf00});
  };
  struct Case {
    std::uint32_t memory, expected, nzcv;
  };
  // Equal (the store runs), greater and less (the branch leaves).
  const Case cases[] = {{40, 40, flag_z | flag_c},
                        {99, 40, flag_c},
                        {7, 40, flag_n}};
  for (const std::size_t entry : {std::size_t{0}, std::size_t{4}}) {
    for (const Case &c : cases) {
      Fixture fixture{generation};
      arm(fixture);
      fixture.data32(0, c.memory);
      auto cpu = Fixture::task(true, entry);
      cpu.registers[0] = 2; // the addend of the add.w
      cpu.registers[1] = c.expected;
      cpu.registers[2] = 5;
      cpu.registers[3] = data_base;
      cpu.registers[12] = entry == 0 ? 0 : 42;
      ::uml::cpu::arm64::aarch32::reset_a32_library_exits();
      ::uml::cpu::arm64::aarch32::count_a32_library_exits(true);
      const auto result = fixture.run(cpu);
      ::uml::cpu::arm64::aarch32::count_a32_library_exits(false);
      const bool stored = c.memory == c.expected;
      require(result.reason == ExitReason::system_call);
      require(cpu.registers[0] == c.memory);
      require(cpu.registers[1] == c.expected);
      require(cpu.registers[2] == (stored ? 0U : 5U));
      require(cpu.registers[12] == 42);
      require(fixture.read32(0) == (stored ? 42U : c.memory));
      require((cpu.nzcv & 0xf000'0000U) == c.nzcv);
      // From the retry target the run is fused: no helper exit when the
      // store runs, one (the deferred LDREX) when the branch leaves.
      if (entry == 4)
        require(::uml::cpu::arm64::aarch32::a32_library_exit_total() ==
                (stored ? 0U : 1U));
    }
  }
  Fixture fixture{generation + 1};
  arm(fixture);
  require(block_instructions(fixture, 4, 8, true) == 6);

  // it eq; cmpeq r0,r1: the compare runs only under its condition.
  for (const bool passes : {false, true}) {
    Fixture it{generation + 2};
    it.code16(0, {0xbf08, 0x4508, 0xdf00});
    auto cpu = Fixture::task(true);
    cpu.registers[0] = 5;
    cpu.registers[1] = 10;
    cpu.nzcv = passes ? flag_z : 0U;
    const auto result = it.run(cpu);
    require(result.reason == ExitReason::system_call);
    require((cpu.nzcv & 0xf000'0000U) == (passes ? flag_n : 0U));
  }

  // Every encoding of the class, 0x4500..0x453f.
  Fixture every{generation + 3};
  constexpr std::array<std::uint32_t, 8> values{
      0, 1, 0x7fff'ffffU, 0x8000'0000U, 0xffff'ffffU, 5, 100, 0x8000'0001U};
  for (std::uint32_t halfword = 0x4500; halfword <= 0x453f; ++halfword) {
    every.code16(0, {static_cast<std::uint16_t>(halfword), 0xdf00});
    auto cpu = Fixture::task(true);
    for (unsigned r = 0; r < values.size(); ++r)
      cpu.registers[r] = values[r];
    const auto result = every.run(cpu);
    require(result.reason == ExitReason::system_call);
    const std::uint32_t a = values[halfword & 7U];
    const std::uint32_t b = values[(halfword >> 3) & 7U];
    const std::uint32_t difference = a - b;
    const std::uint32_t nzcv =
        (difference & flag_n) | (difference == 0U ? flag_z : 0U) |
        (a >= b ? flag_c : 0U) |
        ((((a ^ b) & (a ^ difference)) >> 31) != 0U ? flag_v : 0U);
    require((cpu.nzcv & 0xf000'0000U) == nzcv);
    for (unsigned r = 0; r < values.size(); ++r)
      require(cpu.registers[r] == values[r]);
  }
}


/* ---- The exits of a fused run discard it (rows R10a-R10g) ---------------- */

using ::uml::cpu::EngineEvent;
using Registers = std::initializer_list<std::pair<unsigned, std::uint32_t>>;

struct BlockRun final {
  bool finished{};
  std::size_t retired{};
  std::array<std::uint64_t, 31> registers{};
  std::uint32_t nzcv{};
  std::uint32_t memory{};
  std::uint64_t pc{};
};

[[nodiscard]] arm64::CpuState start_state(bool thumb, std::size_t offset,
                                          Registers registers) {
  auto cpu = Fixture::task(thumb, offset);
  cpu.registers[0] = data_base;
  for (const auto &[index, value] : registers)
    cpu.registers[index] = value;
  return cpu;
}

/* Runs `cpu` until the SVC one block at a time, in at most 100 dispatches,
 * through the executor's own entry (the native translation) or with
 * single-stepping (the semantic control, one instruction per dispatch). */
[[nodiscard]] BlockRun run_blocks(Fixture &fixture, arm64::CpuState cpu,
                                  bool single_step) {
  ::uml::cpu::arm64::JitExecutor executor;
  ::uml::memory::StaticGuestMemory memory;
  const auto generation = fixture.generation();
  require(executor.begin_execution(generation, cpu.pc));
  executor.set_single_step(single_step);
  BlockRun run;
  auto event = EngineEvent::continued;
  for (unsigned dispatch = 0;
       dispatch < 100U && event == EngineEvent::continued; ++dispatch) {
    std::size_t executed = 0;
    event = executor.run_a32_block(cpu, memory, generation, executed);
    run.retired += executed;
  }
  run.finished = event == EngineEvent::system_call;
  run.registers = cpu.registers;
  run.nzcv = cpu.nzcv;
  run.pc = cpu.pc;
  run.memory = fixture.read32(0);
  executor.end_execution();
  return run;
}

/* A loop with an exit that reaches a store-exclusive without a new
 * load-exclusive. The architecture ends it in `retired` instructions with
 * `final_memory` in the word, as single-stepping does; the translation must
 * give the same registers, flags, memory and retirement, and so must the
 * gadget engine (registers and memory). The block that opens the loop holds
 * `fused_block` instructions: the fused run, or one when the shape is not
 * fused. */
void loop_makes_progress(unsigned long generation, bool thumb,
                         const std::vector<std::uint32_t> &arm_words,
                         const std::vector<std::uint16_t> &thumb_halves,
                         std::uint32_t memory, Registers registers,
                         std::size_t retired, std::uint32_t final_memory,
                         Registers final_registers, std::size_t fused_block) {
  Fixture fixture{generation};
  std::size_t offset = 0;
  if (thumb) {
    for (const auto half : thumb_halves) {
      fixture.code16(offset, {half});
      offset += 2;
    }
  } else {
    for (const auto word : arm_words) {
      fixture.code32(offset, {word});
      offset += 4;
    }
  }
  const auto cpu = start_state(thumb, 0, registers);
  require(block_instructions(fixture, 0,
                             thumb ? thumb_halves.size() : arm_words.size(),
                             thumb) == fused_block);

  fixture.data32(0, memory);
  const auto control = run_blocks(fixture, cpu, true);
  require(control.finished && control.retired == retired);
  require(control.memory == final_memory);
  for (const auto &[index, value] : final_registers)
    require(control.registers[index] == value);

  fixture.data32(0, memory);
  const auto native = run_blocks(fixture, cpu, false);
  require(native.finished);
  require(native.retired == control.retired);
  require(native.registers == control.registers);
  require(native.nzcv == control.nzcv);
  require(native.memory == control.memory);

  fixture.data32(0, memory);
  const auto engine =
      ::uml::cpu::make_cpu_engine(::uml::cpu::EngineKind::gadgets);
  require(engine != nullptr);
  auto gadget_cpu = cpu;
  const auto result = fixture.run_on(*engine, gadget_cpu, 1000);
  require(result.reason == ExitReason::system_call);
  require(fixture.read32(0) == final_memory);
  for (const auto &[index, value] : final_registers)
    require(gadget_cpu.registers[index] == value);
}

constexpr std::uint32_t arm_ldrex_r3 = 0xe190'3f9fU;  // ldrex r3, [r0]
constexpr std::uint32_t arm_cmp_r3_r1 = 0xe153'0001U; // cmp r3, r1
constexpr std::uint32_t arm_strex_r12_r2 = 0xe180'cf92U; // strex r12, r2, [r0]
constexpr std::uint32_t arm_cmp_r12_0 = 0xe35c'0000U;
constexpr std::uint32_t arm_strex_r6_r7 = 0xe180'6f97U;  // strex r6, r7, [r0]
constexpr std::uint32_t arm_cmp_r6_0 = 0xe356'0000U;

/* R10a: the taken branch of the run reaches a second STREX that has no LDREX
 * of its own. `1: ldrex r3,[r0]; cmp r3,r1; bne 2f; strex r12,r2,[r0];
 * cmp r12,#0; bne 1b; svc; 2: strex r6,r7,[r0]; cmp r6,#0; bne 1b; svc`
 * with memory 41 and r1 = 42. The word and the byte form. */
void arm_side_exit_loop_ends(unsigned long generation) {
  for (const bool byte : {false, true}) {
    const std::uint32_t load = byte ? 0xe1d0'3f9fU : arm_ldrex_r3;
    const std::uint32_t first = byte ? 0xe1c0'cf92U : arm_strex_r12_r2;
    const std::uint32_t second = byte ? 0xe1c0'6f97U : arm_strex_r6_r7;
    loop_makes_progress(
        generation + (byte ? 1U : 0U), false,
        {load, arm_cmp_r3_r1, arm_branch(ne, 2, 7), first, arm_cmp_r12_0,
         arm_branch(ne, 5, 0), arm_svc, second, arm_cmp_r6_0,
         arm_branch(ne, 9, 0), arm_svc},
        {}, 41, {{1, 42}, {2, 42}, {6, 9}, {7, 43}, {12, 0xdead}}, 7, 43,
        {{3, 41}, {6, 0}, {12, 0xdead}}, 6);
  }
}

/* R10b: the STREX under a condition that fails, then a STREX that needs the
 * LDREX's reservation: `1: ldrex r3,[r0]; cmp r3,r1; strexeq r12,r2,[r0];
 * strex r6,r7,[r0]; cmp r6,#0; bne 1b; svc`, the same with `strexne
 * r12,r4,[r0]` as the fourth word, and the halfword form of the first. */
void arm_condition_failed_store_loop_ends(unsigned long generation) {
  loop_makes_progress(
      generation, false,
      {arm_ldrex_r3, arm_cmp_r3_r1, 0x0180'cf92U, arm_strex_r6_r7,
       arm_cmp_r6_0, arm_branch(ne, 5, 0), arm_svc},
      {}, 41, {{1, 42}, {2, 42}, {6, 9}, {7, 43}, {12, 0xdead}}, 7, 43,
      {{3, 41}, {6, 0}, {12, 0xdead}}, 3);
  loop_makes_progress(
      generation + 1U, false,
      {arm_ldrex_r3, arm_cmp_r3_r1, 0x0180'cf92U, 0x1180'cf94U,
       0xe35c'0000U, arm_branch(ne, 5, 0), arm_svc},
      {}, 41, {{1, 42}, {2, 42}, {4, 55}, {12, 0xdead}}, 7, 55,
      {{3, 41}, {12, 0}}, 3);
  loop_makes_progress(
      generation + 2U, false,
      {0xe1f0'3f9fU, arm_cmp_r3_r1, 0x01e0'cf92U, 0xe1e0'6f97U,
       arm_cmp_r6_0, arm_branch(ne, 5, 0), arm_svc},
      {}, 41, {{1, 42}, {2, 42}, {6, 9}, {7, 43}, {12, 0xdead}}, 7, 43,
      {{3, 41}, {6, 0}, {12, 0xdead}}, 3);
}

/* R10c: the same loops in Thumb: a B<cond>.N, a B<cond>.W, and CBNZ (whose
 * loop retires six, so it is compared with its own control). The status
 * registers are low so that the compares are 16-bit. */
void thumb_side_exit_loops_end(unsigned long generation) {
  constexpr std::uint16_t ldrex_r3[] = {0xe850, 0x3f00};
  constexpr std::uint16_t strex_r5_r2[] = {0xe840, 0x2500};
  constexpr std::uint16_t strex_r6_r7[] = {0xe840, 0x7600};
  constexpr std::uint16_t cmp_r3_r1 = 0x428b;
  constexpr std::uint16_t cmp_r5_0 = 0x2d00;
  constexpr std::uint16_t cmp_r6_0 = 0x2e00;
  constexpr std::uint16_t svc = 0xdf00;
  const Registers regs{{1, 42}, {2, 42}, {5, 9}, {6, 9}, {7, 43}};
  // bne.n
  loop_makes_progress(
      generation, true, {},
      {ldrex_r3[0], ldrex_r3[1], cmp_r3_r1, thumb_branch(ne, 3, 9),
       strex_r5_r2[0], strex_r5_r2[1], cmp_r5_0, thumb_branch(ne, 7, 0), svc,
       strex_r6_r7[0], strex_r6_r7[1], cmp_r6_0, thumb_branch(ne, 12, 0),
       svc},
      41, regs, 7, 43, {{3, 41}, {5, 9}, {6, 0}}, 6);
  // bne.w: B<cond>.W with a six-halfword reach.
  loop_makes_progress(
      generation + 1U, true, {},
      {ldrex_r3[0], ldrex_r3[1], cmp_r3_r1, 0xf040, 0x8005, strex_r5_r2[0],
       strex_r5_r2[1], cmp_r5_0, thumb_branch(ne, 8, 0), svc, strex_r6_r7[0],
       strex_r6_r7[1], cmp_r6_0, thumb_branch(ne, 13, 0), svc},
      41, regs, 7, 43, {{3, 41}, {5, 9}, {6, 0}}, 6);
  // cbnz r3, 2f
  loop_makes_progress(
      generation + 2U, true, {},
      {ldrex_r3[0], ldrex_r3[1], 0xb923, strex_r5_r2[0], strex_r5_r2[1],
       cmp_r5_0, thumb_branch(ne, 6, 0), svc, strex_r6_r7[0], strex_r6_r7[1],
       cmp_r6_0, thumb_branch(ne, 11, 0), svc},
      41, regs, 6, 43, {{3, 41}, {5, 9}, {6, 0}}, 5);
}

/* R10d: a store in an IT block is not fused (the LDREX's block is one
 * instruction), before or after the exits roll back, and its loops end
 * through the semantic path. */
void thumb_it_forms_end(unsigned long generation) {
  constexpr std::uint16_t ldrex_r3[] = {0xe850, 0x3f00};
  constexpr std::uint16_t cmp_r3_r1 = 0x428b;
  constexpr std::uint16_t strex_r5_r2[] = {0xe840, 0x2500};
  constexpr std::uint16_t strex_r5_r4[] = {0xe840, 0x4500};
  constexpr std::uint16_t strex_r6_r7[] = {0xe840, 0x7600};
  constexpr std::uint16_t cmp_r5_0 = 0x2d00;
  constexpr std::uint16_t cmp_r6_0 = 0x2e00;
  constexpr std::uint16_t svc = 0xdf00;
  const Registers regs{{1, 42}, {2, 42}, {4, 55}, {5, 9}, {6, 9}, {7, 43}};
  // it eq; strexeq r5,r2,[r0]; strex r6,r7,[r0]
  const std::vector<std::uint16_t> it_eq{
      ldrex_r3[0], ldrex_r3[1], cmp_r3_r1, 0xbf08, strex_r5_r2[0],
      strex_r5_r2[1], strex_r6_r7[0], strex_r6_r7[1], cmp_r6_0,
      thumb_branch(ne, 9, 0), svc};
  loop_makes_progress(generation, true, {}, it_eq, 41, regs, 8, 43,
                      {{3, 41}, {5, 9}, {6, 0}}, 1);
  // ite eq; strexeq r5,r2,[r0]; strexne r5,r4,[r0]
  const std::vector<std::uint16_t> ite_eq{
      ldrex_r3[0], ldrex_r3[1], cmp_r3_r1, 0xbf0c, strex_r5_r2[0],
      strex_r5_r2[1], strex_r5_r4[0], strex_r5_r4[1], cmp_r5_0,
      thumb_branch(ne, 9, 0), svc};
  loop_makes_progress(generation + 1U, true, {}, ite_eq, 41, regs, 8, 55,
                      {{3, 41}, {5, 0}}, 1);
}

/* R10e: a fused run entered from the executor, the success path first, then
 * the exit. The exit retires the deferred LDREX only: the PC is after it, the
 * reservation is the one it takes, Rt is memory's value, and the middle's
 * write to r4, the flags and every other register are as they were before the
 * block. The loop then ends with r4 raised once, as its single-stepped control
 * ends. */
void rollback_leaves_the_state_at_the_load(unsigned long generation,
                                           bool thumb) {
  Fixture fixture{generation};
  std::size_t units;
  constexpr std::uint32_t ldrex_bytes = 4;
  if (!thumb) {
    // 1: ldrex r3,[r0]; add r4,r4,#1; cmp r3,r1; bne 2f; strex r12,r2,[r0];
    // cmp r12,#0; bne 1b; svc; 2: strex r6,r7,[r0]; cmp r6,#0; bne 1b; svc
    fixture.code32(0, {arm_ldrex_r3, 0xe284'4001U, arm_cmp_r3_r1,
                       arm_branch(ne, 3, 8), arm_strex_r12_r2,
                       arm_cmp_r12_0, arm_branch(ne, 6, 0), arm_svc,
                       arm_strex_r6_r7, arm_cmp_r6_0, arm_branch(ne, 10, 0),
                       arm_svc});
    units = 12;
  } else {
    fixture.code16(0, {0xe850, 0x3f00, 0xf104, 0x0401, 0x428b,
                       thumb_branch(ne, 5, 11), 0xe840, 0x2500, 0x2d00,
                       thumb_branch(ne, 9, 0), 0xdf00, 0xe840, 0x7600,
                       0x2e00, thumb_branch(ne, 14, 0), 0xdf00});
    units = 16;
  }
  // The block is entered at its first instruction, linked or not.
  std::vector<std::byte> code(units * (thumb ? 2 : 4));
  fixture.read_code(0, code);
  const auto key = thumb ? key::t32_key(code_base) : key::a32_key(code_base);
  // The run overwrites two registers (r3 and r4), which a predecessor's chain
  // can have in their hosts: the exit puts them back, and it is linked to.
  require(::uml::cpu::arm64::jit::testing::compile_a32_linked_block(key, code)
              .code.link_target_safe);
  constexpr std::size_t fused = 5; // ldrex, add, cmp, bne, strex
  const auto compiled =
      ::uml::cpu::arm64::jit::testing::compile_a32_block(key, code);
  require(compiled.code.guest_instructions >= fused);

  auto cpu = start_state(thumb, 0, {{1, 42}, {2, 100}, {4, 7}, {7, 43},
                                    {5, 0xa5a5}, {12, 0xdead}});
  fixture.data32(0, 42);
  ::uml::cpu::arm64::JitExecutor executor;
  ::uml::memory::StaticGuestMemory memory;
  const auto generation_id = fixture.generation();
  require(executor.begin_execution(generation_id, cpu.pc));
  ::uml::cpu::arm64::aarch32::reset_a32_library_exits();
  ::uml::cpu::arm64::aarch32::count_a32_library_exits(true);
  std::size_t executed = 0;
  require(executor.run_a32_block(cpu, memory, generation_id, executed) ==
          EngineEvent::continued);
  ::uml::cpu::arm64::aarch32::count_a32_library_exits(false);
  // The success path is the fused translation: no helper exit, the monitor
  // closed. A first store to the page may fail like any, and the pass then
  // repeats, so the memory word is not asserted.
  require(executed >= fused);
  require(::uml::cpu::arm64::aarch32::a32_library_exit_total() == 0);
  require(cpu.exclusive_size == 0);

  // The exit path on the same translation.
  fixture.data32(0, 41);
  cpu.pc = key;
  cpu.registers[3] = 0x5555;
  cpu.registers[4] = 7;
  cpu.registers[5] = 0xa5a5;
  cpu.registers[6] = 9;
  cpu.registers[12] = 0xdead;
  cpu.nzcv = flag_c | flag_v;
  const auto before = cpu.registers;
  ::uml::cpu::arm64::aarch32::reset_a32_library_exits();
  ::uml::cpu::arm64::aarch32::count_a32_library_exits(true);
  executed = 0;
  require(executor.run_a32_block(cpu, memory, generation_id, executed) ==
          EngineEvent::continued);
  ::uml::cpu::arm64::aarch32::count_a32_library_exits(false);
  require(executed == 1);
  require(::uml::cpu::arm64::aarch32::a32_library_exit_total() == 1);
  require(cpu.pc == (thumb ? key::t32_key(code_base + ldrex_bytes)
                           : key::a32_key(code_base + ldrex_bytes)));
  require(cpu.exclusive_size == 4 && cpu.exclusive_address == data_base);
  require(cpu.exclusive_value == 41);
  require(cpu.registers[3] == 41);
  for (unsigned index = 0; index < 31U; ++index)
    require(index == 3U || cpu.registers[index] == before[index]);
  require(cpu.nzcv == (flag_c | flag_v));
  require(fixture.read32(0) == 41);
  // The rest of the loop, against the single-stepped control from the start
  // of the pass.
  std::size_t retired = 0;
  auto event = EngineEvent::continued;
  for (unsigned dispatch = 0; dispatch < 20U && event == EngineEvent::continued;
       ++dispatch) {
    executed = 0;
    event = executor.run_a32_block(cpu, memory, generation_id, executed);
    retired += executed;
  }
  require(event == EngineEvent::system_call);
  executor.end_execution();
  fixture.data32(0, 41);
  auto control_cpu = start_state(thumb, 0, {{1, 42}, {2, 100}, {4, 7}, {7, 43},
                                            {5, 0xa5a5}, {6, 9}, {12, 0xdead}});
  control_cpu.nzcv = flag_c | flag_v;
  const auto control = run_blocks(fixture, control_cpu, true);
  require(control.finished);
  require(cpu.registers[4] == 8 && cpu.registers[6] == 0);
  require(cpu.registers == control.registers && cpu.nzcv == control.nzcv);
  require(fixture.read32(0) == 43 && control.memory == 43);
  require(retired + 1 == control.retired);
}

void byte_and_halfword_runs(unsigned long generation) {
  Fixture fixture{generation};
  // 1: ldrexb r2,[r0]; add r2,r2,#1; strexb r3,r2,[r0]; cmp r3,#0; bne 1b
  // 2: ldrexh r5,[r0]; add r5,r5,#1; strexh r6,r5,[r0]; cmp r6,#0; bne 2b
  fixture.code32(0, {0xe1d0'2f9fU, arm_add_r2_1, 0xe1c0'3f92U, arm_cmp_r3_0,
                     arm_branch(ne, 4, 0),
                     0xe1f0'5f9fU, 0xe285'5001U, 0xe1e0'6f95U, 0xe356'0000U,
                     arm_branch(ne, 9, 5), arm_svc});
  fixture.data32(0, 0x1234'56ffU);
  auto cpu = Fixture::task(false);
  cpu.registers[0] = data_base;
  const auto result = fixture.run(cpu);
  require(result.reason == ExitReason::system_call);
  // The byte wraps to 0 (only the low byte is stored back); the halfword
  // 0x5600 + 1 follows it.
  require(cpu.registers[3] == 0 && cpu.registers[6] == 0);
  require(fixture.read32(0) == 0x1234'5601U);
  // Each run is one block.
  require(block_instructions(fixture, 0, 5, false) == 5);
  require(block_instructions(fixture, 20, 5, false) == 5);
}

void monitor_rules(unsigned long generation) {
  Fixture fixture{generation};
  fixture.data32(0, 10);
  const auto run = [&](std::initializer_list<std::uint32_t> program) {
    fixture.code32(0, program);
    auto cpu = Fixture::task(false);
    cpu.registers[0] = data_base;
    cpu.registers[2] = 99;
    const auto result = fixture.run(cpu);
    require(result.reason == ExitReason::system_call);
    return cpu;
  };
  // A store between the load and the store takes the reservation away.
  fixture.data32(0, 10);
  auto cpu = run({0xe190'1f9fU,  // ldrex r1,[r0]
                  0xe580'2000U,  // str r2,[r0]
                  0xe180'3f91U,  // strex r3,r1,[r0]
                  arm_svc});
  require(cpu.registers[3] == 1 && fixture.read32(0) == 99);
  // CLREX does too.
  fixture.data32(0, 10);
  cpu = run({0xe190'1f9fU, 0xf57f'f01fU, 0xe180'3f91U, arm_svc});
  require(cpu.registers[3] == 1 && fixture.read32(0) == 10);
  // A STREX with no reservation fails.
  fixture.data32(0, 10);
  cpu = run({0xe180'3f92U, arm_svc});
  require(cpu.registers[3] == 1 && fixture.read32(0) == 10);
  // A STREX to another address than the load's fails.
  fixture.data32(0, 10);
  fixture.data32(8, 20);
  cpu = run({0xe190'1f9fU, 0xe280'4008U, 0xe184'3f92U, arm_svc});
  require(cpu.registers[3] == 1 && fixture.read32(8) == 20);
  // The pair succeeds without anything between. It is the host's own load
  // and store exclusive, and the host store fails when anything clears the
  // host monitor in between, such as an interrupt or a context switch. The
  // architecture allows that failure and a guest retries, so the pair gets a
  // few attempts.
  bool stored = false;
  for (int attempt = 0; attempt < 16 && !stored; ++attempt) {
    fixture.data32(0, 10);
    cpu = run({0xe190'1f9fU, 0xe180'3f92U, arm_svc});
    stored = cpu.registers[3] == 0;
  }
  require(stored && fixture.read32(0) == 99);
}

void faults_and_alignment(unsigned long generation) {
  Fixture fixture{generation};
  fixture.code32(0, {arm_ldrex_r2, arm_add_r2_1, arm_strex_r3_r2, arm_svc});
  // A misaligned address is an alignment fault at the load.
  auto cpu = Fixture::task(false);
  cpu.registers[0] = data_base + 2;
  cpu.registers[2] = 1234;
  auto result = fixture.run(cpu);
  require(result.reason == ExitReason::memory_fault);
  require(result.fault.alignment);
  require(result.fault.address == data_base + 2);
  require(result.retired_instructions == 0);
  require(cpu.registers[2] == 1234);
  // An unmapped address is a read fault at the load.
  cpu = Fixture::task(false);
  cpu.registers[0] = 0x6000'0000U;
  result = fixture.run(cpu);
  require(result.reason == ExitReason::memory_fault);
  require(!result.fault.alignment);
  require(result.fault.address == 0x6000'0000U);
  require(result.retired_instructions == 0);
}

/* Two threads add through the kernel's cmpxchg helper (arm64 Linux's
 * kuser32.S, word for word, with its store-release exclusive), which does not
 * fuse: the software reservations and the tracked stores of the slow path
 * keep the count exact. */
void two_threads_through_kuser_cmpxchg(unsigned long generation) {
  constexpr std::uint32_t kuser_page = 0xffff'0000U;
  constexpr std::size_t helper = 0xfc0;
  Fixture fixture{generation};
  fixture.map_code_alias(kuser_page);
  fixture.code32(helper, {0xe192'3f9fU, 0xe053'3000U, 0x0182'3e91U,
                          0x0333'0001U, 0x0aff'fffaU, 0xf57f'f05bU,
                          0xe273'0000U, 0xe12f'ff1eU});
  // old = [r2]; do { new = old + 1 } while (cmpxchg(old, new, r2) != 0)
  fixture.code32(0, {0xe592'0000U,   // ldr r0, [r2]
                     0xe280'1001U,   // add r1, r0, #1
                     0xe300'cfc0U,   // movw r12, #0x0fc0
                     0xe34f'cfffU,   // movt r12, #0xffff
                     0xe12f'ff3cU,   // blx r12
                     0xe350'0000U,   // cmp r0, #0
                     arm_branch(ne, 6, 0), 0xe254'4001U,
                     arm_branch(ne, 8, 0), arm_svc});
  fixture.data32(0, 0);
  constexpr unsigned iterations = 5000;
  std::atomic<bool> go{false};
  std::atomic<unsigned> done{0};
  const auto worker = [&] {
    const auto engine = Fixture::new_engine();
    auto cpu = Fixture::task(false);
    cpu.registers[2] = data_base;
    cpu.registers[4] = iterations;
    while (!go.load())
      std::this_thread::yield();
    for (;;) {
      const auto result = fixture.run_on(*engine, cpu, 1u << 20);
      if (result.reason == ExitReason::system_call)
        break;
      require(result.reason == ExitReason::instruction_budget ||
              result.reason == ExitReason::interrupt);
    }
    ++done;
  };
  /* A helper that waited for the other vCPU's publication inside its own
   * would never end; the watchdog turns that into a failure. */
  uml::testing::Watchdog watchdog{"two vCPUs through the kuser helper",
                                  std::chrono::seconds{90}};
  BigThread first{worker};
  BigThread second{worker};
  go = true;
  first.join();
  second.join();
  require(done == 2);
  require(fixture.read32(0) == 2 * iterations);
}

void two_threads_count_exactly(unsigned long generation) {
  Fixture fixture{generation};
  // r4 iterations of an atomic increment of [r0], then svc.
  fixture.code32(0, {arm_ldrex_r2, arm_add_r2_1, arm_strex_r3_r2, arm_cmp_r3_0,
                     arm_branch(ne, 4, 0), 0xe254'4001U, arm_branch(ne, 6, 0),
                     arm_svc});
  fixture.data32(0, 0);
  constexpr unsigned iterations = 20000;
  std::atomic<bool> go{false};
  std::atomic<unsigned> done{0};
  const auto worker = [&] {
    const auto engine = Fixture::new_engine();
    auto cpu = Fixture::task(false);
    cpu.registers[0] = data_base;
    cpu.registers[4] = iterations;
    while (!go.load())
      std::this_thread::yield();
    // The budget bounds each call; keep running until the loop ends.
    for (;;) {
      const auto result = fixture.run_on(*engine, cpu, 1u << 20);
      if (result.reason == ExitReason::system_call)
        break;
      require(result.reason == ExitReason::instruction_budget ||
              result.reason == ExitReason::interrupt);
    }
    ++done;
  };
  BigThread first{worker};
  BigThread second{worker};
  go = true;
  first.join();
  second.join();
  require(done == 2);
  require(fixture.read32(0) == 2 * iterations);
}

void ordinary_store_beats_the_reservation(unsigned long generation) {
  Fixture fixture{generation};
  // One thread increments with LL/SC; the other adds 1000 with a plain
  // load-add-store loop that runs concurrently. LL/SC increments are never
  // lost to an ordinary store that lands inside its window, but the plain
  // thread's own read-modify-write is not atomic, so only the LL/SC thread's
  // contribution is checked: the counter in its own word.
  fixture.code32(0, {arm_ldrex_r2, arm_add_r2_1, arm_strex_r3_r2, arm_cmp_r3_0,
                     arm_branch(ne, 4, 0), 0xe254'4001U, arm_branch(ne, 6, 0),
                     arm_svc});
  // Plain thread: str to a neighbouring word of the same line, repeatedly.
  fixture.code32(64, {0xe580'1004U, 0xe254'4001U, arm_branch(ne, 18, 16),
                      arm_svc});
  fixture.data32(0, 0);
  std::atomic<bool> go{false};
  const auto atomic_worker = [&] {
    const auto engine = Fixture::new_engine();
    auto cpu = Fixture::task(false);
    cpu.registers[0] = data_base;
    cpu.registers[4] = 20000;
    while (!go.load())
      std::this_thread::yield();
    for (;;) {
      const auto result = fixture.run_on(*engine, cpu, 1u << 20);
      if (result.reason == ExitReason::system_call)
        break;
    }
  };
  const auto plain_worker = [&] {
    const auto engine = Fixture::new_engine();
    auto cpu = Fixture::task(false, 64);
    cpu.registers[0] = data_base;
    cpu.registers[1] = 7;
    cpu.registers[4] = 20000;
    while (!go.load())
      std::this_thread::yield();
    for (;;) {
      const auto result = fixture.run_on(*engine, cpu, 1u << 20);
      if (result.reason == ExitReason::system_call)
        break;
    }
  };
  BigThread first{atomic_worker};
  BigThread second{plain_worker};
  go = true;
  first.join();
  second.join();
  require(fixture.read32(0) == 20000);
}


/* ---- The monitor ends as a whole, and CLREX ends the block --------------- */

constexpr std::uint32_t arm_clrex = 0xf57f'f01fU;
constexpr std::uint32_t arm_ldr_r5_r0 = 0xe590'5000U; // ldr r5, [r0]

/* One block of an executor over `fixture`'s address space.
 *
 * The executor keeps the address of the state it ran until another is run or
 * the run ends, and writes through it then. So it runs a copy the Stepper
 * keeps for each state of the caller (one vCPU each), copied in and back
 * around each block, and a caller's state may be a local that dies first. */
struct Stepper final {
  Stepper(Fixture &fixture, std::uint64_t pc)
      : generation{fixture.generation()} {
    require(executor.begin_execution(generation, pc));
  }
  ~Stepper() { executor.end_execution(); }
  EngineEvent block(arm64::CpuState &cpu) {
    executed = 0;
    auto &held = states[&cpu];
    held = cpu;
    const auto event =
        executor.run_a32_block(held, memory, generation, executed);
    // The FPSR goes back with the state, and the host's environment with it.
    arm64::restore_native_fp_environment(held);
    cpu = held;
    return event;
  }
  std::map<const arm64::CpuState *, arm64::CpuState> states;
  ::uml::cpu::arm64::JitExecutor executor;
  ::uml::memory::StaticGuestMemory memory;
  unsigned long generation;
  std::size_t executed{};
};

/* The end of a Stepper's run writes nothing into a state it was handed, which
 * may be a local that has died by then. */
void stepper_runs_a_state_of_its_own(unsigned long generation) {
  Fixture fixture{generation};
  fixture.code32(0, {arm_svc});
  auto cpu = Fixture::task(false);
  {
    Stepper stepper{fixture, cpu.pc};
    require(stepper.block(cpu) == EngineEvent::system_call);
    // What an executor clears of the state it holds as its run ends.
    cpu.jit_reservation.cleared = true;
    cpu.jit_reservation.renew = true;
  }
  require(cpu.jit_reservation.cleared && cpu.jit_reservation.renew);
}

/* The words that end the monitor name the key as well as the size: a store of
 * zero to each. */
[[nodiscard]] bool clears_the_key(const std::vector<std::uint32_t> &words) {
  constexpr std::uint32_t clear_key =
      0xf900'0000U |
      static_cast<std::uint32_t>(offsetof(arm64::CpuState, exclusive_key) / 8U)
          << 10U |
      (15U << 5U) | 31U; // str xzr, [x15, #exclusive_key]
  for (const auto word : words)
    if (word == clear_key)
      return true;
  return false;
}

/* An unfused load-exclusive opens a software reservation, which a CLREX
 * ends; the store of a fused run ends the monitor too. Whichever ends it, the
 * vCPU is left with no size and no key. */
void monitor_ends_as_a_whole(unsigned long generation) {
  Fixture fixture{generation};
  constexpr std::size_t clrex_offset = 0x40;
  constexpr std::size_t loop_offset = 0x80;
  constexpr int loop_word = loop_offset / 4;
  // The word after the load is no word of a run: the load is one helper.
  fixture.code32(0, {arm_ldrex_r2, arm_ldr_r5_r0, arm_svc});
  fixture.code32(clrex_offset, {arm_clrex, arm_svc});
  fixture.code32(loop_offset,
                 {arm_ldrex_r2, arm_add_r2_1, arm_strex_r3_r2, arm_cmp_r3_0,
                  arm_branch(ne, loop_word + 4, loop_word), arm_svc});
  fixture.data32(0, 5);

  // The generated code ends the key with the size, in both.
  std::vector<std::byte> bytes(2 * 4);
  fixture.read_code(clrex_offset, bytes);
  require(clears_the_key(::uml::cpu::arm64::jit::testing::compile_a32_block(
                             key::a32_key(code_base + clrex_offset), bytes)
                             .code.words));
  bytes.resize(6 * 4);
  fixture.read_code(loop_offset, bytes);
  const auto fused = ::uml::cpu::arm64::jit::testing::compile_a32_block(
      key::a32_key(code_base + loop_offset), bytes);
  require(fused.code.guest_instructions == 5U && clears_the_key(fused.code.words));

  auto cpu = Fixture::task(false);
  cpu.registers[0] = data_base;
  Stepper stepper{fixture, cpu.pc};
  // A reservation, ended by CLREX.
  require(stepper.block(cpu) == EngineEvent::continued);
  require(stepper.executed == 1U && cpu.exclusive_size == 4U &&
          cpu.exclusive_key != 0U);
  cpu.pc = key::a32_key(code_base + clrex_offset);
  const auto cleared = stepper.block(cpu);
  require(cleared == EngineEvent::continued ||
          cleared == EngineEvent::system_call);
  require(cpu.exclusive_size == 0U && cpu.exclusive_key == 0U);
  // The host store may fail now and then, as any may; each attempt ends the
  // monitor whether it did or not.
  for (unsigned attempt = 0; attempt < 16U && fixture.read32(0) != 6U;
       ++attempt) {
    cpu.pc = key::a32_key(code_base + loop_offset);
    // The run is linked to: a failed store goes round again in the same
    // dispatch, and a store that took ends in the SVC after it.
    const auto event = stepper.block(cpu);
    require(event == EngineEvent::continued ||
            event == EngineEvent::system_call);
    require(stepper.executed >= 5U);
    require(cpu.exclusive_size == 0U && cpu.exclusive_key == 0U);
  }
  require(fixture.read32(0) == 6U);
}

constexpr std::uint32_t arm_mov_r1_1 = 0xe3a0'1001U;
constexpr std::uint32_t arm_mov_r2_2 = 0xe3a0'2002U;


/* ---- A fused run against the semantic path ------------------------------ */

/* The state a program leaves, and how many instructions the block that opens
 * it retired. */
struct Outcome final {
  std::array<std::uint64_t, 31> registers{};
  std::uint64_t pc{};
  std::uint32_t nzcv{};
  std::uint32_t memory{};
  std::uint32_t memory_high{};
  std::uint8_t exclusive_size{};
  std::uint64_t exclusive_key{};
  std::size_t retired{};
  std::size_t first_block{};
  bool finished{};
  EngineEvent event{};
  std::uint64_t fault_address{};
  bool fault_alignment{};
  /* The direction of the access that faulted. */
  ::uml::memory::Access fault_access{};
  [[nodiscard]] bool same_state(const Outcome &other) const {
    return registers == other.registers && pc == other.pc &&
           nzcv == other.nzcv && memory == other.memory &&
           memory_high == other.memory_high &&
           exclusive_size == other.exclusive_size &&
           exclusive_key == other.exclusive_key && retired == other.retired &&
           event == other.event &&
           (finished || (fault_address == other.fault_address &&
                         fault_alignment == other.fault_alignment &&
                         fault_access == other.fault_access));
  }
};

/* The word after the one a run works on, from the first. */
[[nodiscard]] constexpr std::uint32_t high_word(std::uint32_t memory) noexcept {
  return ((memory << 7U) | (memory >> 25U)) ^ 0x1357'2468U;
}

/* Another vCPU's ordinary store of the value a word already holds, made while
 * the vCPU under test holds a software reservation on it: the store the
 * architecture says ends the reservation however equal its bytes are. A run of
 * the semantic path takes `remaining` of them, one in each pass, to stand for
 * the host store-exclusives that failed in a native run. */
struct Interference final {
  Fixture &fixture;
  Stepper &writer;
  std::size_t offset;
  unsigned remaining;
  /* The reservation the run holds now has been struck: it fails its store, so
   * one strike fails one pass, however many are left. */
  bool struck{};
  void strike() {
    auto cpu = Fixture::task(false, writer_offset);
    cpu.registers[0] = data_base + static_cast<std::uint32_t>(offset);
    cpu.registers[1] = fixture.read32(offset);
    require(writer.block(cpu) == EngineEvent::system_call);
    --remaining;
    struck = true;
  }
  /* str r1, [r0]; svc, which a test puts at this offset. */
  static constexpr std::size_t writer_offset = 0x200;
};

/* Runs one program, as the executor does one block at a time, on a stepper
 * that is native (the block the compiler fuses) or single-stepping (the
 * semantic library's own reading of every instruction). `memory` is the
 * word the run works on, at `offset` in the data, and the word after it is
 * derived from it. With `interference`, the run is struck while it holds a
 * reservation, as many times as the interference has left. */
[[nodiscard]] Outcome run_outcome(Fixture &fixture, Stepper &stepper,
                                  arm64::CpuState cpu, std::uint32_t memory,
                                  std::size_t offset = 0,
                                  Interference *interference = nullptr,
                                  std::size_t clrex_offset = 0) {
  fixture.data32(offset, memory);
  fixture.data32(offset + 4U, high_word(memory));
  Outcome outcome;
  auto event = EngineEvent::continued;
  for (unsigned dispatch = 0;
       dispatch < 100U && event == EngineEvent::continued; ++dispatch) {
    event = stepper.block(cpu);
    if (dispatch == 0U)
      outcome.first_block = stepper.executed;
    outcome.retired += stepper.executed;
    if (interference != nullptr) {
      if (cpu.exclusive_size == 0U)
        interference->struck = false;
      else if (interference->remaining != 0U && !interference->struck &&
               event == EngineEvent::continued)
        interference->strike();
    }
  }
  outcome.event = event;
  outcome.finished = event == EngineEvent::system_call;
  if (!outcome.finished) {
    outcome.fault_address = stepper.executor.fault_address();
    outcome.fault_alignment = stepper.executor.fault_alignment();
    outcome.fault_access = stepper.executor.fault_access();
  }
  outcome.registers = cpu.registers;
  outcome.pc = cpu.pc;
  outcome.nzcv = cpu.nzcv;
  outcome.exclusive_size = cpu.exclusive_size;
  outcome.exclusive_key = cpu.exclusive_key;
  outcome.memory = fixture.read32(offset);
  outcome.memory_high = fixture.read32(offset + 4U);
  /* A run that ends on a fault may leave its reservation open (a store that
   * faulted has no say in the monitor), which makes the executor's next
   * dispatches track the stores: a CLREX block ends it. */
  if (clrex_offset != 0U && cpu.exclusive_size != 0U) {
    cpu.pc = key::a32_key(code_base + static_cast<std::uint32_t>(clrex_offset));
    (void)stepper.block(cpu);
  }
  return outcome;
}

/* A host store-exclusive may fail where the architecture lets any fail (a
 * thread preempted between the load and the store loses its monitor), and the
 * guest's loop then goes round once more. A native pass that did is the
 * control's state with the loop's counter register higher by the rounds it
 * made more, and, in a run that counts them, that many passes more retired.
 * `more_rounds` is that number, or zero when the pass differs from the control
 * in any other way, so only a difference of exactly that shape is run again
 * and any other is the row's failure. The row runs such a pass again, up to
 * `most_rounds` times in all, and a bug that makes it go round every time is
 * not run away from. */
constexpr unsigned most_rounds = 8;

/* The same for a loop that counts in several registers, each of which the
 * rounds raise by one: zero unless every counter is higher by the same
 * number of rounds. */
[[nodiscard]] unsigned
more_rounds(const std::array<std::uint64_t, 31> &native,
            const std::array<std::uint64_t, 31> &control,
            std::span<const unsigned> counters) {
  unsigned rounds = 0U;
  auto expected = control;
  for (const auto counter : counters) {
    if (counter >= 15U)
      return 0U;
    const auto more = native[counter] - control[counter];
    if (more == 0U || more > most_rounds || (rounds != 0U && more != rounds))
      return 0U;
    rounds = static_cast<unsigned>(more);
    expected[counter] += more;
  }
  return expected == native ? rounds : 0U;
}

[[nodiscard]] unsigned
more_rounds(const std::array<std::uint64_t, 31> &native,
            const std::array<std::uint64_t, 31> &control, unsigned counter) {
  return more_rounds(native, control, std::span<const unsigned>{&counter, 1U});
}

/* One pass of a linked loop through the dispatcher: how it ended, in how
 * many dispatches, the state it ended in, and the words at the program's
 * data when it ended, the loop's own at offset 0 and the predecessor's store
 * at offset 64. */
struct LinkedLoopPass final {
  EngineEvent event{};
  unsigned dispatches{};
  arm64::CpuState cpu{};
  std::uint32_t memory{};
  std::uint32_t side{};
  /* The guest instructions the pass retired, over all its dispatches. */
  std::size_t retired{};
};

/* How many dispatches a pass takes. Once the links are trained (from the
 * third pass of a program), a loop that is a link target is one dispatch,
 * from its predecessor through its own branch back to the system call,
 * however many rounds it goes round, and one that is not (the run that
 * overwrites a third register) is the predecessor's dispatch and the loop's,
 * or more. Before that the links are made on the way and any number does. */
enum class PassDispatches { any, one, several };

[[nodiscard]] constexpr PassDispatches
dispatches_of_a_pass(bool link_target, unsigned round) {
  return round < 2U ? PassDispatches::any
                    : link_target ? PassDispatches::one : PassDispatches::several;
}

[[nodiscard]] constexpr bool
dispatches_are(PassDispatches expected, unsigned dispatches) {
  return expected == PassDispatches::any ||
         (expected == PassDispatches::one ? dispatches == 1U : dispatches >= 2U);
}

/* What the loop of a pass is: the registers it counts in (see more_rounds),
 * the guest instructions one round of it retires, from its load to its branch
 * back, and the dispatches its pass takes. */
struct LoopShape final {
  std::span<const unsigned> counters;
  unsigned round_words{};
  PassDispatches dispatches{};
};

/* The pass of a loop whose fused store lost its reservation (see more_rounds)
 * is the control's own end of the program, in registers, flags, pc, memory and
 * the monitor the stores end, with the loop's counters higher by the rounds
 * it went round more, the retired count higher by the words of those rounds,
 * the dispatches of any pass of the loop, and the predecessor's store as it
 * made it. Any other pass is not a loss. */
[[nodiscard]] bool a_lost_linked_pass(const LinkedLoopPass &pass,
                                      const BlockRun &control,
                                      const LoopShape &shape) {
  if (pass.event != EngineEvent::system_call || !control.finished ||
      pass.cpu.nzcv != control.nzcv || pass.cpu.pc != control.pc ||
      pass.memory != control.memory || pass.side != 0x1234U ||
      pass.cpu.exclusive_size != 0U || pass.cpu.exclusive_key != 0U ||
      pass.cpu.jit_reservation.cleared ||
      !dispatches_are(shape.dispatches, pass.dispatches))
    return false;
  const auto rounds =
      more_rounds(pass.cpu.registers, control.registers, shape.counters);
  return rounds != 0U &&
         pass.retired == control.retired + std::size_t{rounds} * shape.round_words;
}

/* A program of one ISA and the shape of its loop: the load-exclusive, the
 * middle words, the store-exclusive, a compare of the status and the branch
 * back, then the system call. The run is the block's first five words. */
struct Shape final {
  bool thumb{};
  std::vector<std::uint32_t> arm;
  std::vector<std::uint16_t> halves;
  /* The program ends in its system call, not a fault. */
  bool finishes{true};
  /* The block holds a host load-exclusive and store-exclusive, between which
   * no word touches memory. */
  bool host_pair{true};
  /* Some start leaves the run, which is then discarded and runs the
   * load-exclusive again one instruction at a time. */
  bool may_leave{false};
  /* The base register r0 and the register r6, which the programs that open
   * a reservation of their own use. */
  std::uint32_t r0{data_base};
  /* The register the store-exclusive reports in. */
  unsigned status{3};
  /* The word (ARM) or halfword (Thumb) index the program is entered at: a
   * failure exit placed before the loop leaves the load later in the code. */
  std::size_t entry{};
  /* r1 is the word the run works on, as a compare against it expects. */
  bool r1_is_memory{};
  [[nodiscard]] std::size_t entry_offset() const noexcept {
    return entry * (thumb ? 2U : 4U);
  }
};

void load_program(Fixture &fixture, const Shape &shape) {
  if (shape.thumb) {
    for (std::size_t index = 0; index < shape.halves.size(); ++index)
      fixture.code16(index * 2U, {shape.halves[index]});
  } else {
    for (std::size_t index = 0; index < shape.arm.size(); ++index)
      fixture.code32(index * 4U, {shape.arm[index]});
  }
}

/* Between the host load-exclusive and the host store-exclusive of a fused run
 * the code touches no memory: only register instructions and the run's own
 * conditional exits, so that nothing but another agent's write can end the
 * monitor. A load of the guest's flags from CpuState there would be one. */
[[nodiscard]] bool pair_is_register_only(
    const std::vector<std::uint32_t> &words) {
  using ::uml::cpu::arm64::exclusive_run_word_kind;
  using ::uml::cpu::arm64::ExclusiveRunWord;
  // LDXP and LDAXP, STXP and STLXP of the doubleword run.
  const auto is_load = [](std::uint32_t word) {
    return exclusive_run_word_kind(word) == ExclusiveRunWord::load_exclusive ||
           (word & 0xbfff'0000U) == 0x887f'0000U;
  };
  const auto is_store = [](std::uint32_t word) {
    return exclusive_run_word_kind(word) == ExclusiveRunWord::store_exclusive ||
           (word & 0xbfe0'0000U) == 0x8820'0000U;
  };
  std::size_t index = 0;
  while (index < words.size() && !is_load(words[index]))
    ++index;
  for (++index; index < words.size(); ++index) {
    if (is_store(words[index]))
      return true;
    // The load/store group of the instruction set.
    if ((words[index] & 0x0a00'0000U) == 0x0800'0000U)
      return false;
    // A barrier (DMB, DSB, ISB) may end the monitor as well.
    if ((words[index] & 0xffff'f01fU) == 0xd503'301fU)
      return false;
  }
  return false;
}

/* The register sets and flags a run is tried with. The first value of r1 and
 * the flags make the middle's result and flags different in every field. */
struct Start final {
  std::uint32_t memory;
  std::uint32_t r1;
  std::uint32_t r2;
  std::uint32_t nzcv;
};

[[nodiscard]] std::vector<Start> starts() {
  std::vector<Start> all;
  for (const std::uint32_t memory : {0U, 1U, 0x7fff'ffffU, 0x8000'0000U,
                                     0xffff'ffffU, 0x1234'5678U})
    for (const std::uint32_t r1 : {0U, 3U, 0x8000'0000U, 0xffff'ffffU})
      for (const std::uint32_t nzcv :
           {0U, flag_n, flag_z, flag_c, flag_v, flag_c | flag_v,
            flag_n | flag_z | flag_c | flag_v})
        all.push_back({memory, r1, 0x0f0f'0f0fU, nzcv});
  return all;
}

/* Every start of a program, native against single-stepped, in the plain
 * variant of the block and in the variant a second vCPU's reservation calls
 * for. The run must be one fused block of `block` instructions in both. */
void fused_matches_semantic(unsigned long generation, const Shape &shape,
                            std::size_t block) {
  for (const bool tracked : {false, true}) {
    Fixture fixture{generation + (tracked ? 1U : 0U)};
    load_program(fixture, shape);
    {
      std::vector<std::byte> bytes(
          (shape.thumb ? shape.halves.size() * 2U : shape.arm.size() * 4U) -
          shape.entry_offset());
      fixture.read_code(shape.entry_offset(), bytes);
      const auto base = code_base + static_cast<std::uint32_t>(shape.entry_offset());
      const auto key = shape.thumb ? key::t32_key(base) : key::a32_key(base);
      const auto compiled =
          tracked ? ::uml::cpu::arm64::jit::testing::compile_a32_tracked_block(
                        key, bytes)
                  : ::uml::cpu::arm64::jit::testing::compile_a32_linked_block(
                        key, bytes);
      require(compiled.code.guest_instructions >= block);
      if (shape.host_pair)
        require(pair_is_register_only(compiled.code.words));
    }
    fixture.code32(0x100, {0xe198'4f9fU, 0xe598'5000U, arm_svc});
    const auto start = [&](const Start &state) {
      auto cpu = Fixture::task(shape.thumb, shape.entry_offset());
      cpu.registers[0] = shape.r0;
      cpu.registers[1] = state.r1;
      cpu.registers[6] = data_base + 128U;
      cpu.registers[2] = state.r2;
      cpu.registers[3] = 0xdead'beefU;
      cpu.nzcv = state.nzcv;
      return cpu;
    };
    auto holder = Fixture::task(false, 0x100);
    holder.registers[8] = data_base + 64U;
    std::optional<Stepper> holding;
    if (tracked) {
      holding.emplace(fixture, holder.pc);
      require(holding->block(holder) == EngineEvent::continued);
      require(holder.exclusive_size == 4U);
    }
    auto first = Fixture::task(shape.thumb, shape.entry_offset());
    Stepper native{fixture, first.pc};
    Stepper control{fixture, first.pc};
    control.executor.set_single_step(true);
    for (const auto &state : starts()) {
      const auto semantic =
          run_outcome(fixture, control, start(state), state.memory);
      require(semantic.finished == shape.finishes);
      // The host store fails now and then, as any may, and the loop goes
      // round again: such a pass is run again.
      Outcome fused;
      for (unsigned attempt = 0; attempt < 16U; ++attempt) {
        fused = run_outcome(fixture, native, start(state), state.memory);
        if (fused.same_state(semantic) &&
            (shape.may_leave || fused.first_block >= block))
          break;
      }
      if (!fused.same_state(semantic) ||
          (!shape.may_leave && fused.first_block < block)) {
        std::fprintf(stderr,
                     "program %lx memory %x r1 %x nzcv %x tracked %d block "
                     "%zu of %zu\n",
                     generation, state.memory, state.r1, state.nzcv, tracked,
                     fused.first_block, block);
        for (unsigned r = 0; r < 15U; ++r)
          if (fused.registers[r] != semantic.registers[r])
            std::fprintf(stderr, "  r%u fused %llx semantic %llx\n", r,
                         static_cast<unsigned long long>(fused.registers[r]),
                         static_cast<unsigned long long>(semantic.registers[r]));
        std::fprintf(stderr,
                     "  nzcv %x %x memory %x %x retired %zu %zu\n", fused.nzcv,
                     semantic.nzcv, fused.memory, semantic.memory,
                     fused.retired, semantic.retired);
      }
      require(fused.same_state(semantic) &&
              (shape.may_leave || fused.first_block >= block));
    }
  }
}


/* The start states of a failed store: the first pass from each, and the pass
 * after it, which starts from the flags of the compare of a failed status. */
[[nodiscard]] std::vector<Start> failed_starts() {
  std::vector<Start> all;
  for (const std::uint32_t memory : {0x7fff'ffffU, 0xffff'ffffU, 0x1234'5678U})
    for (const std::uint32_t r1 : {3U, 0x8000'0000U})
      for (const std::uint32_t nzcv :
           {0U, flag_c, flag_n | flag_z | flag_c | flag_v})
        all.push_back({memory, r1, 0x0f0f'0f0fU, nzcv});
  return all;
}

/* The program without its loop: the store-exclusive, the MRS that observes
 * the flags if there is one, and the system call. A failed store ends it with
 * a status of 1. */
[[nodiscard]] Shape single_pass(Shape shape) {
  if (shape.thumb) {
    shape.halves.resize(shape.halves.size() - 3U); // cmp, bne, svc
    shape.halves.push_back(0xdf00);
  } else {
    shape.arm.resize(shape.arm.size() - 3U);
    shape.arm.push_back(arm_svc);
  }
  return shape;
}

/* A host store-exclusive may fail, and the guest's loop then goes round again
 * from what the failed pass left: the registers the middle wrote, the status,
 * and the flags of the compare of that status. The first host store-exclusive
 * to a page the guest has not yet written through its own mapping fails, which
 * gives each trial a failed attempt on a page of its own. The semantic path is
 * struck by another vCPU's store of the same value, as many times as the
 * native run went round, and the two must end in the same whole state: as a
 * loop, whose next attempt starts from the failed one's state, and as one
 * pass (`loops` false), which ends at the failed attempt itself. */
void failed_store_matches_semantic(unsigned long generation, const Shape &shape,
                                   bool loops) {
  const auto trials = failed_starts();
  unsigned failed_total = 0;
  for (const bool tracked : {false, true}) {
    Fixture fixture{generation + (tracked ? 1U : 0U), 2, trials.size()};
    load_program(fixture, shape);
    fixture.code32(0x100, {0xe198'4f9fU, 0xe598'5000U, arm_svc});
    fixture.code32(Interference::writer_offset, {0xe580'1000U, arm_svc});
    auto holder = Fixture::task(false, 0x100);
    holder.registers[8] = data_base + 64U;
    std::optional<Stepper> holding;
    if (tracked) {
      holding.emplace(fixture, holder.pc);
      require(holding->block(holder) == EngineEvent::continued);
      require(holder.exclusive_size == 4U);
    }
    auto first = Fixture::task(shape.thumb, shape.entry_offset());
    Stepper native{fixture, first.pc};
    Stepper control{fixture, first.pc};
    control.executor.set_single_step(true);
    Stepper writer{fixture, Fixture::task(false, Interference::writer_offset).pc};
    std::size_t index = 0;
    for (const auto &state : trials) {
      const std::size_t offset = index++ * guest_page;
      const auto start = [&] {
        auto cpu = Fixture::task(shape.thumb, shape.entry_offset());
        cpu.registers[0] = data_base + static_cast<std::uint32_t>(offset);
        cpu.registers[1] = shape.r1_is_memory ? state.memory : state.r1;
        cpu.registers[2] = state.r2;
        cpu.registers[3] = 0xdead'beefU;
        cpu.registers[6] = data_base + 128U;
        cpu.nzcv = state.nzcv;
        return cpu;
      };
      const auto fused =
          run_outcome(fixture, native, start(), state.memory, offset);
      const auto once =
          run_outcome(fixture, control, start(), state.memory, offset);
      require(fused.finished && once.finished &&
              once.registers[shape.status] == 0U);
      unsigned failures = 0;
      if (loops) {
        const auto pass = once.retired - 1U; // all but the system call
        require(fused.retired >= once.retired &&
                (fused.retired - once.retired) % pass == 0U);
        failures = static_cast<unsigned>((fused.retired - once.retired) / pass);
      } else {
        require(fused.registers[shape.status] <= 1U);
        failures = fused.registers[shape.status] == 1U ? 1U : 0U;
      }
      Interference strike{fixture, writer, offset, failures};
      const auto expected =
          failures == 0U
              ? once
              : run_outcome(fixture, control, start(), state.memory, offset,
                            &strike);
      require(strike.remaining == 0U);
      if (!fused.same_state(expected)) {
        std::fprintf(stderr,
                     "failed store %lx memory %x r1 %x nzcv %x tracked %d "
                     "loops %d failures %u\n",
                     generation, state.memory, state.r1, state.nzcv, tracked,
                     loops, failures);
        for (unsigned r = 0; r < 15U; ++r)
          if (fused.registers[r] != expected.registers[r])
            std::fprintf(stderr, "  r%u fused %llx semantic %llx\n", r,
                         static_cast<unsigned long long>(fused.registers[r]),
                         static_cast<unsigned long long>(expected.registers[r]));
        std::fprintf(stderr, "  nzcv %x %x memory %x %x retired %zu %zu\n",
                     fused.nzcv, expected.nzcv, fused.memory, expected.memory,
                     fused.retired, expected.retired);
      }
      require(fused.same_state(expected));
      failed_total += failures;
    }
  }
  require(failed_total != 0U);
}

constexpr std::uint32_t arm_mrs_r4_apsr = 0xe10f'4000U;

/* The flags the middle leaves reach what follows the store: with `observe`,
 * an MRS right after it keeps them in r4, since the compare of the status
 * that ends the loop would otherwise replace every one. */
[[nodiscard]] Shape arm_shape(std::initializer_list<std::uint32_t> middle,
                              bool observe) {
  Shape shape;
  shape.arm = {arm_ldrex_r2};
  shape.arm.insert(shape.arm.end(), middle);
  shape.arm.push_back(arm_strex_r3_r2);
  if (observe)
    shape.arm.push_back(arm_mrs_r4_apsr);
  shape.arm.push_back(arm_cmp_r3_0);
  shape.arm.push_back(arm_branch(ne, static_cast<int>(shape.arm.size()), 0));
  shape.arm.push_back(arm_svc);
  return shape;
}

[[nodiscard]] Shape thumb_shape(std::initializer_list<std::uint16_t> middle,
                                bool observe) {
  Shape shape;
  shape.thumb = true;
  shape.halves = {0xe850, 0x2f00}; // ldrex r2, [r0]
  shape.halves.insert(shape.halves.end(), middle);
  shape.halves.insert(shape.halves.end(), {0xe840, 0x2300}); // strex r3, r2
  if (observe)
    shape.halves.insert(shape.halves.end(), {0xf3ef, 0x8400}); // mrs r4, apsr
  shape.halves.push_back(0x2b00); // cmp r3, #0
  shape.halves.push_back(
      thumb_branch(ne, static_cast<int>(shape.halves.size()), 0));
  shape.halves.push_back(0xdf00);
  return shape;
}

/* The model the failed-store trials rest on: the semantic path struck k times goes
 * round k times, one failed pass for each strike, and then finishes with the
 * state a run that was never struck leaves. */
void strikes_fail_one_pass_each(unsigned long generation) {
  const auto shape = arm_shape({0xe292'2001U, 0xe052'2001U}, true);
  constexpr unsigned most = 3;
  Fixture fixture{generation, 2, most + 1U};
  load_program(fixture, shape);
  fixture.code32(Interference::writer_offset, {0xe580'1000U, arm_svc});
  auto first = Fixture::task(false);
  Stepper control{fixture, first.pc};
  control.executor.set_single_step(true);
  Stepper writer{fixture, Fixture::task(false, Interference::writer_offset).pc};
  const auto start = [&](std::size_t offset) {
    auto cpu = Fixture::task(false);
    cpu.registers[0] = data_base + static_cast<std::uint32_t>(offset);
    cpu.registers[1] = 3;
    cpu.registers[2] = 0x0f0f'0f0fU;
    cpu.registers[3] = 0xdead'beefU;
    cpu.nzcv = flag_c;
    return cpu;
  };
  constexpr std::uint32_t memory = 0x1234'5678U;
  const auto once = run_outcome(fixture, control, start(0), memory, 0);
  require(once.finished && once.registers[3] == 0U);
  const auto pass = once.retired - 1U; // all but the system call
  for (unsigned strikes = 1; strikes <= most; ++strikes) {
    const std::size_t offset = strikes * guest_page;
    Interference strike{fixture, writer, offset, strikes};
    const auto struck =
        run_outcome(fixture, control, start(offset), memory, offset, &strike);
    require(strike.remaining == 0U);
    require(struck.finished && struck.retired == once.retired + strikes * pass);
    // The last pass starts from the compare of a failed status, so only the
    // flags the first pass started from can differ: the memory does not.
    require(struck.memory == once.memory && struck.registers[3] == 0U);
  }
}

/* Flag-setting operations between the pair: ADDS, SUBS, RSBS, MOVS, MVNS and
 * the logical ones, in the 16-bit Thumb encodings the Android runtime's lock
 * and counter sequences use, and in the 32-bit ones and the ARM ones. The
 * arithmetic ones set every flag; the logical ones keep V, and C unless a
 * shift gives one, so each is tried with every flag state, and with the flags
 * read back right after the store as well as at the end of the loop. */
void flag_setting_middles_fuse(unsigned long generation) {
  unsigned long id = generation;
  const auto both = [&](auto make, std::size_t block) {
    for (const bool observe : {false, true}) {
      fused_matches_semantic(id, make(observe), block + (observe ? 1U : 0U));
      id += 2;
      failed_store_matches_semantic(id, make(observe), true);
      id += 2;
      failed_store_matches_semantic(id, single_pass(make(observe)), false);
      id += 2;
    }
  };
  for (const auto mid : {0xe292'2001U, // adds r2, r2, #1
                         0xe252'2001U, // subs r2, r2, #1
                         0xe272'2000U, // rsbs r2, r2, #0
                         0xe092'2001U, // adds r2, r2, r1
                         0xe052'2001U, // subs r2, r2, r1
                         0xe091'2182U, // adds r2, r1, r2, lsl #3
                         0xe012'2001U, // ands r2, r2, r1
                         0xe032'2001U, // eors r2, r2, r1
                         0xe192'2001U, // orrs r2, r2, r1
                         0xe1d2'2001U, // bics r2, r2, r1
                         0xe3b0'2005U, // movs r2, #5
                         0xe3f0'2005U, // mvns r2, #5
                         0xe1b0'2001U, // movs r2, r1
                         0xe1b0'2181U, // movs r2, r1, lsl #3
                         0xe1b0'21a1U, // movs r2, r1, lsr #3
                         0xe1b0'21c1U, // movs r2, r1, asr #3
                         0xe1b0'21e1U, // movs r2, r1, ror #3
                         0xe212'2102U, // ands r2, r2, #0x80000000
                         0xe392'24ffU}) // orrs r2, r2, #0xff000000
    both([&](bool observe) { return arm_shape({mid}, observe); }, 5);
  for (const std::uint16_t mid :
       {0x3201, // adds r2, #1
        0x3a01, // subs r2, #1
        0x2205, // movs r2, #5
        0x1cca, // adds r2, r1, #3
        0x1eca, // subs r2, r1, #3
        0x1852, // adds r2, r2, r1
        0x1a52, // subs r2, r2, r1
        0x424a, // negs r2, r1
        0x400a, // ands r2, r1
        0x404a, // eors r2, r1
        0x430a, // orrs r2, r1
        0x438a, // bics r2, r1
        0x43ca, // mvns r2, r1
        0x000a, // movs r2, r1
        0x00ca, // lsls r2, r1, #3
        0x08ca, // lsrs r2, r1, #3
        0x10ca}) // asrs r2, r1, #3
    both([&](bool observe) { return thumb_shape({mid}, observe); }, 5);
  // 32-bit Thumb.
  both([](bool o) { return thumb_shape({0xf112, 0x0201}, o); }, 5); // adds.w
  both([](bool o) { return thumb_shape({0xf1b2, 0x0201}, o); }, 5); // subs.w
  both([](bool o) { return thumb_shape({0xea12, 0x0201}, o); }, 5); // ands.w
  both([](bool o) { return thumb_shape({0xea52, 0x02c1}, o); }, 5); // orrs.w
  // Two of them: the second reads what the first set.
  both([](bool o) { return arm_shape({0xe292'2001U, 0xe052'2001U}, o); }, 6);
  both([](bool o) { return thumb_shape({0x3201, 0x1a52}, o); }, 6);
}


constexpr std::uint32_t arm_ldrexd_r2_r3 = 0xe1b0'2f9fU;
constexpr std::uint32_t arm_ldaexd_r2_r3 = 0xe1b0'2e9fU;
constexpr std::uint32_t arm_ldrexd_r0_r1 = 0xe1b0'0f9fU; // base is the target
constexpr std::uint32_t arm_ldrexdne_r2_r3 = 0x11b0'2f9fU;
constexpr std::uint32_t arm_ldrex_r5_r6 = 0xe196'5f9fU;

/* LDREXD then CLREX is an atomic 64-bit load that leaves no monitor. The
 * pair is one block of two instructions, however the address, the registers
 * and the monitor the vCPU holds beforehand are, and every fault it meets is
 * the single instruction's. */
void atomic_pair_load_matches_semantic(unsigned long generation) {
  unsigned long id = generation;
  const auto arm = [&](std::vector<std::uint32_t> words, std::size_t block,
                       std::uint32_t r0 = data_base, bool finishes = true) {
    Shape shape;
    shape.arm = std::move(words);
    shape.finishes = finishes;
    shape.host_pair = false;
    shape.r0 = r0;
    fused_matches_semantic(id, shape, block);
    id += 2;
  };
  const auto thumb = [&](std::vector<std::uint16_t> halves, std::size_t block,
                         std::uint32_t r0 = data_base, bool finishes = true) {
    Shape shape;
    shape.thumb = true;
    shape.halves = std::move(halves);
    shape.finishes = finishes;
    shape.host_pair = false;
    shape.r0 = r0;
    fused_matches_semantic(id, shape, block);
    id += 2;
  };
  arm({arm_ldrexd_r2_r3, arm_clrex, arm_svc}, 2);
  arm({arm_ldaexd_r2_r3, arm_clrex, arm_svc}, 2);
  arm({arm_ldrexd_r0_r1, arm_clrex, arm_svc}, 2);
  // A monitor of the vCPU's own, opened before and ended by the pair.
  arm({arm_ldrex_r5_r6, arm_ldrexd_r2_r3, arm_clrex, arm_svc}, 1);
  // Under a condition, or with no CLREX after it, it is the helper's.
  arm({arm_ldrexdne_r2_r3, arm_clrex, arm_svc}, 1);
  arm({arm_ldrexd_r2_r3, arm_mov_r1_1, arm_svc}, 1);
  thumb({0xe8d0, 0x237f, 0xf3bf, 0x8f2f, 0xdf00}, 2);
  thumb({0xe8d0, 0x23ff, 0xf3bf, 0x8f2f, 0xdf00}, 2);
  thumb({0xe8d0, 0x017f, 0xf3bf, 0x8f2f, 0xdf00}, 2);
  // Not doubleword aligned, and not mapped: the faults of the single
  // instruction, with the registers it leaves.
  arm({arm_ldrexd_r2_r3, arm_clrex, arm_svc}, 0, data_base + 4U, false);
  arm({arm_ldrexd_r2_r3, arm_clrex, arm_svc}, 0, data_base + 1U, false);
  arm({arm_ldrexd_r2_r3, arm_clrex, arm_svc}, 0, 0x6000'0000U, false);
  thumb({0xe8d0, 0x237f, 0xf3bf, 0x8f2f, 0xdf00}, 0, data_base + 4U, false);
  thumb({0xe8d0, 0x237f, 0xf3bf, 0x8f2f, 0xdf00}, 0, 0x6000'0000U, false);
}


/* ---- The doubleword run ---------------------------------------------------*/

constexpr std::uint32_t arm_strexd_r4_r2_r3 = 0xe1a0'4f92U;
constexpr std::uint32_t arm_strexd_r4_r6_r7 = 0xe1a0'4f96U;
constexpr std::uint32_t arm_cmp_r4_0 = 0xe354'0000U;
constexpr std::uint32_t arm_cmp_r2_r1 = 0xe152'0001U;
constexpr std::uint32_t arm_mrs_r5_apsr = 0xe10f'5000U;

/* ldrexd r2, r3, [r0]; <middle>; strexd r4, <regs>, [r0]; [mrs r5]; cmp r4,
 * #0; bne loop; svc. */
[[nodiscard]] Shape arm_pair_shape(std::initializer_list<std::uint32_t> middle,
                                   bool observe, bool other_regs = false) {
  Shape shape;
  shape.host_pair = true;
  shape.status = 4;
  shape.arm = {arm_ldrexd_r2_r3};
  shape.arm.insert(shape.arm.end(), middle);
  shape.arm.push_back(other_regs ? arm_strexd_r4_r6_r7 : arm_strexd_r4_r2_r3);
  if (observe)
    shape.arm.push_back(arm_mrs_r5_apsr);
  shape.arm.push_back(arm_cmp_r4_0);
  shape.arm.push_back(arm_branch(ne, static_cast<int>(shape.arm.size()), 0));
  shape.arm.push_back(arm_svc);
  return shape;
}

[[nodiscard]] Shape thumb_pair_shape(std::initializer_list<std::uint16_t> middle,
                                     bool observe, bool other_regs = false) {
  Shape shape;
  shape.thumb = true;
  shape.status = 4;
  shape.halves = {0xe8d0, 0x237f}; // ldrexd r2, r3, [r0]
  shape.halves.insert(shape.halves.end(), middle);
  // strexd r4, r2, r3, [r0] or strexd r4, r6, r7, [r0]
  shape.halves.insert(shape.halves.end(),
                      {0xe8c0, other_regs ? std::uint16_t{0x6774}
                                          : std::uint16_t{0x2374}});
  if (observe)
    shape.halves.insert(shape.halves.end(), {0xf3ef, 0x8500}); // mrs r5, apsr
  shape.halves.push_back(0x2c00); // cmp r4, #0
  shape.halves.push_back(
      thumb_branch(ne, static_cast<int>(shape.halves.size()), 0));
  shape.halves.push_back(0xdf00);
  return shape;
}

/* LDREXD, the arithmetic of a 64-bit value in two registers, STREXD: the
 * counter of a 64-bit statistic, a 64-bit negate, a 64-bit swap. The carry
 * runs from the low word to the high one through the host flags the first
 * leaves, or from the guest's flags when an ADC opens the run. */
void doubleword_runs_fuse(unsigned long generation) {
  unsigned long id = generation;
  const auto both = [&](auto make, std::size_t block) {
    for (const bool observe : {false, true}) {
      fused_matches_semantic(id, make(observe), block + (observe ? 1U : 0U));
      id += 2;
      failed_store_matches_semantic(id, make(observe), true);
      id += 2;
      failed_store_matches_semantic(id, single_pass(make(observe)), false);
      id += 2;
    }
  };
  using Words = std::initializer_list<std::uint32_t>;
  const auto arm_run = [&](Words middle, std::size_t block,
                           bool other_regs = false) {
    both([&](bool o) { return arm_pair_shape(middle, o, other_regs); }, block);
  };
  arm_run({}, 4);
  arm_run({0xe292'2001U, 0xe2a3'3000U}, 6); // adds r2, r2, #1; adc r3, r3, #0
  arm_run({0xe252'2001U, 0xe2c3'3000U}, 6); // subs r2, r2, #1; sbc r3, r3, #0
  arm_run({0xe092'2001U, 0xe2a3'3000U}, 6); // adds r2, r2, r1; adc r3, r3, #0
  arm_run({0xe2a2'2001U}, 5);               // adc r2, r2, #1: the guest's carry
  arm_run({0xe0b2'2001U, 0xe2a3'3000U}, 6); // adcs r2, r2, r1; adc r3, r3, #0
  arm_run({0xe0d2'2001U, 0xe2c3'3000U}, 6); // sbcs r2, r2, r1; sbc r3, r3, #0
  arm_run({0xe272'2000U, 0xe2e3'3000U}, 6); // rsbs r2, r2, #0; rsc r3, r3, #0
  arm_run({0xe3a0'2005U, 0xe3a0'3007U}, 6); // mov r2, #5; mov r3, #7
  arm_run({0xe182'2001U, 0xe023'3001U}, 6); // orr r2, r2, r1; eor r3, r3, r1
  arm_run({0xe1a0'2003U}, 5);               // mov r2, r3
  // The store takes other registers than the load's: the new value built
  // from the old one.
  arm_run({0xe292'6001U, 0xe2a3'7000U}, 6, true); // adds r6, r2, #1; adc r7, r3, #0
  arm_run({0xe1a0'6002U, 0xe1a0'7003U}, 6, true); // mov r6, r2; mov r7, r3
  const auto thumb_run = [&](std::initializer_list<std::uint16_t> middle,
                             std::size_t block, bool other_regs = false) {
    both([&](bool o) { return thumb_pair_shape(middle, o, other_regs); },
         block);
  };
  thumb_run({}, 4);
  thumb_run({0x3201, 0xf143, 0x0300}, 6);         // adds r2, #1; adc.w r3, r3, #0
  thumb_run({0x3a01, 0xf163, 0x0300}, 6);         // subs r2, #1; sbc.w r3, r3, #0
  thumb_run({0x1852, 0x414b}, 6);                 // adds r2, r2, r1; adcs r3, r1
  thumb_run({0xf142, 0x0201}, 5);                 // adc.w r2, r2, #1
  thumb_run({0x2205, 0x2307}, 6);                 // movs r2, #5; movs r3, #7
  // Under a condition on the store, and with a branch out of the run.
  const auto program = [&](std::vector<std::uint32_t> words, std::size_t block) {
    Shape shape;
    shape.may_leave = true;
    shape.arm = std::move(words);
    fused_matches_semantic(id, shape, block);
    id += 2;
  };
  // ldrexd; cmp r2, r1; strexdeq r4, r6, r7: the compare-and-swap.
  program({arm_ldrexd_r2_r3, arm_cmp_r2_r1, 0x01a0'4f96U, arm_svc}, 3);
  // ldrexd; cmp r2, r1; bne out; strexd; retry.
  program({arm_ldrexd_r2_r3, arm_cmp_r2_r1, arm_branch(ne, 2, 6),
           arm_strexd_r4_r6_r7, arm_cmp_r4_0, arm_branch(ne, 5, 0), arm_svc},
          6);
  // Not doubleword aligned, not mapped: the single instruction's faults.
  for (const std::uint32_t r0 : {data_base + 4U, data_base + 1U, 0x6000'0000U}) {
    Shape shape = arm_pair_shape({0xe292'2001U, 0xe2a3'3000U}, false);
    shape.finishes = false;
    shape.r0 = r0;
    fused_matches_semantic(id, shape, 0);
    id += 2;
  }
}

/* ---- The compare-and-swap shape: a barrier and a backward exit --------- */

constexpr std::uint32_t arm_strex_r3_r6 = 0xe180'3f96U;  // strex r3, r6, [r0]
constexpr std::uint32_t arm_eor_r4_r2_r1 = 0xe022'4001U; // eor r4, r2, r1
constexpr std::uint32_t arm_dmb_ish = 0xf57f'f05bU;
constexpr std::uint32_t arm_dmb_ishst = 0xf57f'f05aU;
constexpr std::uint32_t arm_dmb_sy = 0xf57f'f05fU;
constexpr std::uint32_t a64_dmb_ish = 0xd503'3bbfU;
constexpr std::uint32_t a64_dmb_ishst = 0xd503'3abfU;

/* `1: ldrex r2, [r0]; [eor r4, r2, r1]; cmp r2, r1; bne fail; [dmb]; strex r3,
 * r6, [r0]; cmp r3, #0; bne 1b; svc`. With `backward` the failure is an svc
 * placed before the loop, as the compiler lays out a compare-and-swap whose
 * failure code is out of line; otherwise it is the svc that ends the loop. A
 * single pass (`loops` false) has no retry. */
[[nodiscard]] Shape arm_cas_shape(bool backward, bool extra_write,
                                  std::uint32_t barrier, bool loops) {
  Shape shape;
  shape.may_leave = true;
  shape.r1_is_memory = true;
  auto &words = shape.arm;
  if (backward) {
    words.push_back(arm_svc);
    shape.entry = 1;
  }
  const int load = static_cast<int>(words.size());
  words.push_back(arm_ldrex_r2);
  if (extra_write)
    words.push_back(arm_eor_r4_r2_r1);
  words.push_back(arm_cmp_r2_r1);
  const int exit_at = static_cast<int>(words.size());
  words.push_back(0);
  if (barrier != 0U)
    words.push_back(barrier);
  words.push_back(arm_strex_r3_r6);
  if (loops) {
    words.push_back(arm_cmp_r3_0);
    words.push_back(arm_branch(ne, static_cast<int>(words.size()), load));
  }
  words.push_back(arm_svc);
  const int fail = backward ? 0 : static_cast<int>(words.size()) - 1;
  words[static_cast<std::size_t>(exit_at)] = arm_branch(ne, exit_at, fail);
  return shape;
}

[[nodiscard]] Shape thumb_cas_shape(bool backward, bool extra_write,
                                    std::initializer_list<std::uint16_t> barrier,
                                    bool loops) {
  Shape shape;
  shape.thumb = true;
  shape.may_leave = true;
  shape.r1_is_memory = true;
  auto &halves = shape.halves;
  if (backward) {
    halves.push_back(0xdf00);
    shape.entry = 1;
  }
  const int load = static_cast<int>(halves.size());
  halves.insert(halves.end(), {0xe850, 0x2f00}); // ldrex r2, [r0]
  if (extra_write)
    halves.insert(halves.end(), {0xea82, 0x0401}); // eor.w r4, r2, r1
  halves.push_back(0x428a);                        // cmp r2, r1
  const int exit_at = static_cast<int>(halves.size());
  halves.push_back(0);
  halves.insert(halves.end(), barrier);
  halves.insert(halves.end(), {0xe840, 0x6300}); // strex r3, r6, [r0]
  if (loops) {
    halves.push_back(0x2b00); // cmp r3, #0
    halves.push_back(thumb_branch(ne, static_cast<int>(halves.size()), load));
  }
  halves.push_back(0xdf00);
  const int fail = backward ? 0 : static_cast<int>(halves.size()) - 1;
  halves[static_cast<std::size_t>(exit_at)] = thumb_branch(ne, exit_at, fail);
  return shape;
}

/* ldrexd r2, r3, [r0]; cmp r2, r1; bne fail; [dmb]; strexd r4, r6, r7, [r0];
 * cmp r4, #0; bne 1b; svc: the 64-bit compare-and-swap. */
[[nodiscard]] Shape arm_cas_pair_shape(bool backward, std::uint32_t barrier,
                                       bool loops) {
  Shape shape;
  shape.may_leave = true;
  shape.r1_is_memory = true;
  shape.status = 4;
  auto &words = shape.arm;
  if (backward) {
    words.push_back(arm_svc);
    shape.entry = 1;
  }
  const int load = static_cast<int>(words.size());
  words.push_back(arm_ldrexd_r2_r3);
  words.push_back(arm_cmp_r2_r1);
  const int exit_at = static_cast<int>(words.size());
  words.push_back(0);
  if (barrier != 0U)
    words.push_back(barrier);
  words.push_back(arm_strexd_r4_r6_r7);
  if (loops) {
    words.push_back(arm_cmp_r4_0);
    words.push_back(arm_branch(ne, static_cast<int>(words.size()), load));
  }
  words.push_back(arm_svc);
  const int fail = backward ? 0 : static_cast<int>(words.size()) - 1;
  words[static_cast<std::size_t>(exit_at)] = arm_branch(ne, exit_at, fail);
  return shape;
}

/* Every start of each shape, native against single-stepped: a swap that takes,
 * one whose compare finds another value, a store whose reservation is lost (the
 * host store failing, or another vCPU's store of the same value), in the plain
 * and the tracked variant, as a loop and as one pass. The fused block holds the
 * whole loop; the barrier shapes and the 64-bit one are fused as well.
 * Mutant: a conditional branch to code before the run is not accepted (it
 * is `continues_past`), so the block is one instruction and the row finds
 * that the run did not fuse. */
void cas_shapes_match_semantic(unsigned long generation) {
  unsigned long id = generation;
  const auto each = [&](const Shape &looping, const Shape &single,
                        std::size_t block) {
    fused_matches_semantic(id, looping, block);
    id += 2;
    failed_store_matches_semantic(id, looping, true);
    id += 2;
    failed_store_matches_semantic(id, single, false);
    id += 2;
  };
  for (const bool backward : {false, true})
    for (const bool extra : {false, true})
      for (const std::uint32_t barrier :
           {0U, arm_dmb_ish, arm_dmb_ishst, arm_dmb_sy})
        each(arm_cas_shape(backward, extra, barrier, true),
             arm_cas_shape(backward, extra, barrier, false),
             6U + (extra ? 1U : 0U) + (barrier != 0U ? 1U : 0U));
  const std::initializer_list<std::uint16_t> none{};
  const std::initializer_list<std::uint16_t> ish{0xf3bf, 0x8f5b};
  const std::initializer_list<std::uint16_t> ishst{0xf3bf, 0x8f5a};
  for (const bool backward : {false, true})
    for (const bool extra : {false, true})
      for (const auto barrier : {none, ish, ishst})
        each(thumb_cas_shape(backward, extra, barrier, true),
             thumb_cas_shape(backward, extra, barrier, false),
             6U + (extra ? 1U : 0U) + (barrier.size() != 0U ? 1U : 0U));
  for (const bool backward : {false, true})
    for (const std::uint32_t barrier : {0U, arm_dmb_ish, arm_dmb_ishst})
      each(arm_cas_pair_shape(backward, barrier, true),
           arm_cas_pair_shape(backward, barrier, false),
           6U + (barrier != 0U ? 1U : 0U));
}

/* The barrier is never inside the host pair (it may end the monitor): the
 * store is a store-release, and the barrier of the guest follows it, as a
 * full barrier or a store barrier according to its option. Without a barrier
 * the store is the plain exclusive store.
 * Mutants: the barrier is emitted inside the pair; the store is not a
 * release; the barrier after the store is left out; a store barrier is
 * emitted as a full one. */
void cas_barrier_stays_outside_the_pair(unsigned long generation) {
  struct Case {
    Shape shape;
    std::uint32_t after;
  };
  const std::vector<Case> cases{
      {arm_cas_shape(false, false, 0, true), 0},
      {arm_cas_shape(false, false, arm_dmb_ish, true), a64_dmb_ish},
      {arm_cas_shape(true, true, arm_dmb_sy, true), a64_dmb_ish},
      {arm_cas_shape(false, true, arm_dmb_ishst, true), a64_dmb_ishst},
      {thumb_cas_shape(false, false, {0xf3bf, 0x8f5b}, true), a64_dmb_ish},
      {thumb_cas_shape(true, false, {0xf3bf, 0x8f5a}, true), a64_dmb_ishst},
      {arm_cas_pair_shape(false, arm_dmb_ish, true), a64_dmb_ish},
      {arm_cas_pair_shape(true, arm_dmb_ishst, true), a64_dmb_ishst}};
  unsigned long id = generation;
  for (const auto &item : cases) {
    Fixture fixture{id++};
    load_program(fixture, item.shape);
    std::vector<std::byte> bytes(
        (item.shape.thumb ? item.shape.halves.size() * 2U
                          : item.shape.arm.size() * 4U) -
        item.shape.entry_offset());
    fixture.read_code(item.shape.entry_offset(), bytes);
    const auto base =
        code_base + static_cast<std::uint32_t>(item.shape.entry_offset());
    const auto compiled =
        ::uml::cpu::arm64::jit::testing::compile_a32_linked_block(
            item.shape.thumb ? key::t32_key(base) : key::a32_key(base), bytes);
    const auto &words = compiled.code.words;
    require(pair_is_register_only(words));
    std::size_t load = words.size();
    std::size_t store = words.size();
    for (std::size_t index = 0; index < words.size() && store == words.size();
         ++index) {
      const auto kind = ::uml::cpu::arm64::exclusive_run_word_kind(words[index]);
      const bool is_pair_load =
          kind == ::uml::cpu::arm64::ExclusiveRunWord::load_exclusive ||
          (words[index] & 0xbfff'0000U) == 0x887f'0000U;
      const bool is_store =
          kind == ::uml::cpu::arm64::ExclusiveRunWord::store_exclusive ||
          (words[index] & 0xbfe0'0000U) == 0x8820'0000U;
      if (load == words.size() && is_pair_load)
        load = index;
      else if (load != words.size() && is_store)
        store = index;
    }
    require(load < store && store + 1U < words.size());
    // The release bit of the exclusive store.
    require(((words[store] >> 15U) & 1U) == (item.after != 0U ? 1U : 0U));
    if (item.after != 0U)
      require(words[store + 1U] == item.after);
    else
      require((words[store + 1U] & 0xffff'f01fU) != 0xd503'301fU);
  }
}

/* A fault on either access of the run is the single instruction's: the load of
 * an unmapped or a misaligned word before anything retires, the store of a word
 * that is read-only after the instructions in between, with the registers as
 * the semantic path leaves them.
 * Mutant: the store's translation for write falls into the slow path as a
 * fault at the load, so the load and the instructions in between do not
 * retire. */
void cas_faults_match_semantic(unsigned long generation) {
  const auto shape = arm_cas_shape(false, true, arm_dmb_ish, true);
  Fixture fixture{generation};
  load_program(fixture, shape);
  fixture.map_code_alias(0xffff'0000U);
  Stepper native{fixture, Fixture::task(false).pc};
  Stepper control{fixture, Fixture::task(false).pc};
  control.executor.set_single_step(true);
  struct Access {
    std::uint32_t address;
    std::size_t retired;
    bool alignment;
    /* The direction of the access that faults: the load's read, or the
     * store's write. */
    bool write;
  };
  // The kernel's page of helpers is readable and not writable: its word is the
  // load's, and the compare against it holds, so the store is what faults.
  constexpr std::uint32_t read_only = 0xffff'0800U;
  for (const auto &access : {Access{0x6000'0000U, 0U, false, false},
                             Access{data_base + 2U, 0U, true, false},
                             Access{read_only, 5U, false, true}}) {
    const auto start = [&] {
      auto cpu = Fixture::task(false);
      cpu.registers[0] = access.address;
      cpu.registers[1] = 0;
      cpu.registers[2] = 0x1111;
      cpu.registers[3] = 0x2222;
      cpu.registers[4] = 0x3333;
      cpu.registers[6] = 0x77;
      cpu.nzcv = flag_c | flag_v;
      return cpu;
    };
    const auto semantic = run_outcome(fixture, control, start(), 0);
    const auto fused = run_outcome(fixture, native, start(), 0);
    require(!semantic.finished && semantic.event == EngineEvent::memory_fault);
    require(semantic.fault_address == access.address);
    require(semantic.fault_alignment == access.alignment);
    require(semantic.fault_access == (access.write ? ::uml::memory::Access::write
                                                    : ::uml::memory::Access::read));
    require(semantic.retired == access.retired);
    // Whether the reservation is still open after a store that faulted is
    // not the architecture's to say (a single-stepped run ends it as old, a
    // native one has not run as many dispatches), so it is not compared.
    require(fused.registers == semantic.registers && fused.pc == semantic.pc &&
            fused.nzcv == semantic.nzcv && fused.memory == semantic.memory &&
            fused.retired == semantic.retired && fused.event == semantic.event &&
            fused.fault_address == semantic.fault_address &&
            fused.fault_alignment == semantic.fault_alignment &&
            fused.fault_access == semantic.fault_access);
  }
}

/* A signal that lands between the load and the store ends the reservation, so
 * the store fails and the loop goes round again. Whatever of the run is
 * discarded must leave the registers and the flags as they were before the load
 * (but the load's), so that the signal's frame saves what the architecture
 * says. The run is entered natively and single-stepped, a signal ends the
 * reservation at the first dispatch that leaves one open, and both end in the
 * same state.
 * Mutant: the discarded run publishes the registers it wrote, so the signal
 * frame sees the run's result in r4. */
void cas_signal_between_the_load_and_the_store(unsigned long generation) {
  const auto shape = arm_cas_shape(false, true, arm_dmb_ish, true);
  Fixture fixture{generation};
  load_program(fixture, shape);
  Stepper native{fixture, Fixture::task(false).pc};
  Stepper control{fixture, Fixture::task(false).pc};
  control.executor.set_single_step(true);
  struct Result {
    std::array<std::uint64_t, 31> first_registers{};
    std::uint32_t first_nzcv{};
    std::uint8_t first_size{};
    std::size_t first_retired{};
    bool signalled{};
    arm64::CpuState final_state{};
    std::uint32_t memory{};
    bool finished{};
  };
  const auto run = [&](Stepper &stepper, std::uint32_t memory,
                       std::uint32_t expected) {
    fixture.data32(0, memory);
    auto cpu = Fixture::task(false);
    cpu.registers[0] = data_base;
    cpu.registers[1] = expected;
    cpu.registers[2] = 0x1111;
    cpu.registers[3] = 0x2222;
    cpu.registers[4] = 0x3333;
    cpu.registers[6] = 0x77;
    cpu.nzcv = flag_c | flag_v;
    Result result;
    auto event = EngineEvent::continued;
    for (unsigned dispatch = 0; dispatch < 100U && event == EngineEvent::continued;
         ++dispatch) {
      event = stepper.block(cpu);
      if (dispatch == 0U) {
        result.first_registers = cpu.registers;
        result.first_nzcv = cpu.nzcv;
        result.first_size = cpu.exclusive_size;
        result.first_retired = stepper.executed;
      }
      if (!result.signalled && event == EngineEvent::continued &&
          cpu.exclusive_size != 0U) {
        cpu.exclusive_size = 0;
        cpu.exclusive_key = 0;
        result.signalled = true;
      }
    }
    result.finished = event == EngineEvent::system_call;
    result.final_state = cpu;
    result.memory = fixture.read32(0);
    return result;
  };
  for (const std::uint32_t memory : {41U, 0x8000'0000U}) {
    for (const bool matches : {true, false}) {
      const auto expected = matches ? memory : memory + 1U;
      const auto semantic = run(control, memory, expected);
      // The host store may fail on a page it has not written, as any may.
      Result fused;
      for (unsigned attempt = 0; attempt < 16U; ++attempt) {
        fused = run(native, memory, expected);
        if (fused.final_state.registers == semantic.final_state.registers)
          break;
      }
      require(semantic.finished && fused.finished);
      require(semantic.signalled == true && semantic.first_retired == 1U);
      require(fused.final_state.registers == semantic.final_state.registers);
      require(fused.final_state.nzcv == semantic.final_state.nzcv);
      require(fused.memory == semantic.memory);
      require(fused.final_state.exclusive_size == 0U &&
              fused.final_state.exclusive_key == 0U);
      require(semantic.memory == (matches ? 0x77U : memory));
      if (!matches) {
        // The discarded run: the load alone retired, with the registers and
        // the flags as before it, and the reservation it opened is open.
        require(fused.signalled && fused.first_retired == 1U);
        require(fused.first_size == 4U);
        require(fused.first_nzcv == (flag_c | flag_v));
        for (unsigned index = 0; index < 31U; ++index)
          require(fused.first_registers[index] ==
                  (index == 2U ? memory
                               : semantic.first_registers[index]));
      }
    }
  }
}

/* Two vCPUs increment a counter by compare-and-swap, with a barrier before the
 * store and the retry to the top: no increment is lost. A run whose compare
 * finds the other's value is discarded, and the retry reloads it.
 * The first increment of each is staged: both vCPUs load the counter, the
 * first makes its increment, and only then does the second compare, so its
 * compare is a mismatch (a stale value) that must leave the run without a
 * store. After it the vCPUs run free against each other.
 * Mutant: the compare's branch is not taken out of the run, so the store
 * writes a value made from a stale one: the counter is 1, not 2, after the
 * staged increments, and increments are lost. */
void two_threads_count_by_compare_and_swap(unsigned long generation) {
  Fixture fixture{generation};
  fixture.code32(0, {0xe590'1000U,  // 0: ldr r1, [r0]
                     0xe281'5001U,  // 1: add r5, r1, #1
                     0xe356'0000U,  // 2: cmp r6, #0
                     0x1f00'0000U,  // 3: svcne (the staging stop)
                     arm_ldrex_r2,  // 4: ldrex r2, [r0]
                     arm_cmp_r2_r1, // 5: cmp r2, r1
                     arm_branch(ne, 6, 0), arm_dmb_ish,
                     0xe180'3f95U,  // 8: strex r3, r5, [r0]
                     arm_cmp_r3_0, arm_branch(ne, 10, 0),
                     0xe254'4001U,  // 11: subs r4, r4, #1
                     arm_branch(ne, 12, 0), arm_svc});
  fixture.data32(0, 0);
  constexpr unsigned iterations = 20000;
  std::atomic<bool> go{false};
  std::atomic<unsigned> done{0};
  std::atomic<unsigned> staged{0};
  std::atomic<unsigned> stage{0};
  const auto run_until_system_call = [&](::uml::cpu::CpuEngine &engine,
                                        auto &cpu) {
    for (;;) {
      const auto result = fixture.run_on(engine, cpu, 1u << 20);
      if (result.reason == ExitReason::system_call)
        return;
      require(result.reason == ExitReason::instruction_budget ||
              result.reason == ExitReason::interrupt);
    }
  };
  const auto worker = [&](unsigned index) {
    const auto engine = Fixture::new_engine();
    auto cpu = Fixture::task(false);
    const auto entry = cpu.pc;
    cpu.registers[0] = data_base;
    cpu.registers[4] = 1;  // the staged increment
    cpu.registers[6] = 1;  // stop after the load
    while (!go.load())
      std::this_thread::yield();
    run_until_system_call(*engine, cpu);
    require(cpu.registers[1] == 0U);  // both loaded the zero
    ++staged;
    while (staged.load() != 2U)
      std::this_thread::yield();
    // The first vCPU increments, then the second, whose value is stale.
    while (stage.load() != index)
      std::this_thread::yield();
    cpu.registers[6] = 0;
    run_until_system_call(*engine, cpu);
    require(fixture.read32(0) == index + 1U);
    ++stage;
    while (stage.load() != 2U)
      std::this_thread::yield();
    cpu.pc = entry;
    cpu.registers[4] = iterations - 1U;
    run_until_system_call(*engine, cpu);
    ++done;
  };
  uml::testing::Watchdog watchdog{"two vCPUs by compare-and-swap",
                                  std::chrono::seconds{90}};
  BigThread first{[&] { worker(0); }};
  BigThread second{[&] { worker(1); }};
  go = true;
  first.join();
  second.join();
  require(done == 2);
  require(fixture.read32(0) == 2 * iterations);
}

/* A CLREX ends its block: the vCPU's reservation is over, so the executor
 * must see the block return and end the reservation, and the code after the
 * CLREX does not run as the store-tracked variant a reservation calls for. */
void clrex_ends_its_block(unsigned long generation) {
  Fixture fixture{generation};
  fixture.code32(0, {arm_clrex, arm_mov_r1_1, arm_mov_r2_2, arm_svc});
  // The Thumb CLREX is the 32-bit word f3bf 8f2f.
  fixture.code16(0x40, {0xf3bf, 0x8f2f, 0x2101, 0x2202, 0xdf00});
  std::vector<std::byte> arm_bytes(4 * 4);
  fixture.read_code(0, arm_bytes);
  require(::uml::cpu::arm64::jit::testing::compile_a32_block(
              key::a32_key(code_base), arm_bytes)
              .code.guest_instructions == 1U);
  std::vector<std::byte> thumb_bytes(5 * 2);
  fixture.read_code(0x40, thumb_bytes);
  require(::uml::cpu::arm64::jit::testing::compile_a32_block(
              key::t32_key(code_base + 0x40), thumb_bytes)
              .code.guest_instructions == 1U);

  auto cpu = Fixture::task(false);
  Stepper stepper{fixture, cpu.pc};
  require(stepper.block(cpu) == EngineEvent::continued);
  require(stepper.executed == 1U && cpu.registers[1] == 0U);
  require(stepper.block(cpu) == EngineEvent::system_call);
  require(cpu.registers[1] == 1U && cpu.registers[2] == 2U);
}

/* A CLREX inside an IT block ends its block too, and the exit keeps the IT
 * state that follows it: `itt eq; clrexeq; moveq` runs the move under the
 * block's own condition, and the conditional CLREX clears the monitor only
 * when it executes, so the store-exclusive after it fails exactly then. */
void clrex_in_an_it_block(unsigned long generation) {
  Fixture fixture{generation};
  fixture.code16(0, {0xe850, 0x2f00,  // ldrex r2,[r0]
                     0x2900,          // cmp r1,#0
                     0xbf04,          // itt eq
                     0xf3bf, 0x8f2f,  // clrexeq
                     0x2505,          // moveq r5,#5
                     0x2609,          // movs r6,#9
                     0x222a,          // movs r2,#42
                     0xe840, 0x2300,  // strex r3,r2,[r0]
                     0xdf00});
  for (const bool executes : {true, false}) {
    fixture.data32(0, 40);
    auto cpu = Fixture::task(true);
    cpu.registers[0] = data_base;
    cpu.registers[1] = executes ? 0U : 1U;
    cpu.registers[3] = 7;
    const auto result = fixture.run(cpu);
    require(result.reason == ExitReason::system_call);
    require(cpu.registers[6] == 9U);
    if (executes) {
      // The monitor was cleared: the store failed and memory is unchanged.
      require(cpu.registers[3] == 1U && cpu.registers[5] == 5U);
      require(fixture.read32(0) == 40U);
    } else {
      require(cpu.registers[3] == 0U && cpu.registers[5] == 0U);
      require(fixture.read32(0) == 42U);
    }
  }
}

/* While another vCPU holds a software reservation, every store is tracked and
 * a fused run takes its tracked variant. The variant fuses the same run: the
 * block retires its instructions at once, makes no helper call and leaves no
 * reservation, where a variant that declined would run the load-exclusive
 * alone and arm one. */
void tracked_variant_fuses_the_run(unsigned long generation, bool thumb) {
  Fixture fixture{generation};
  fixture.code32(0x100, {0xe198'4f9fU, 0xe598'5000U, arm_svc}); // ldrex r4,[r8]
  if (thumb)
    fixture.code16(0, {0xe850, 0x2f00, 0x440a, 0xe840, 0x2300, 0x2b00,
                       thumb_branch(ne, 6, 0), 0xdf00});
  else
    fixture.code32(0, {arm_ldrex_r2, arm_add_r2_1, arm_strex_r3_r2,
                       arm_cmp_r3_0, arm_branch(ne, 4, 0), arm_svc});
  fixture.data32(0, 40);
  fixture.data32(64, 7);

  auto holder = Fixture::task(false, 0x100);
  holder.registers[8] = data_base + 64U;
  Stepper holding{fixture, holder.pc};
  require(holding.block(holder) == EngineEvent::continued);
  require(holding.executed == 1U && holder.exclusive_size == 4U);

  auto cpu = Fixture::task(thumb);
  cpu.registers[0] = data_base;
  cpu.registers[1] = 2;
  Stepper stepper{fixture, cpu.pc};
  ::uml::cpu::arm64::aarch32::reset_a32_library_exits();
  ::uml::cpu::arm64::aarch32::count_a32_library_exits(true);
  const auto first_pc = cpu.pc;
  // The host store may fail now and then; the retry is the same fused block.
  for (unsigned attempt = 0; attempt < 16U && fixture.read32(0) == 40U;
       ++attempt) {
    cpu.pc = first_pc;
    require(stepper.block(cpu) == EngineEvent::continued);
    require(stepper.executed == 5U);
    require(cpu.exclusive_size == 0U && cpu.exclusive_key == 0U);
  }
  ::uml::cpu::arm64::aarch32::count_a32_library_exits(false);
  require(::uml::cpu::arm64::aarch32::a32_library_exit_total() == 0);
  require(cpu.registers[3] == 0U && fixture.read32(0) == (thumb ? 42U : 41U));
  /* The holder's reservation is intact and its own granule unwritten. */
  require(holder.exclusive_size == 4U && fixture.read32(64) == 7U);
}

/* The variant is the block's own: both fuse the run, so both mark the store of
 * the run as a direct write, which the executor requires of a variant. */
void tracked_variant_has_the_blocks_stores(unsigned long generation) {
  Fixture fixture{generation};
  fixture.code32(0, {arm_ldrex_r2, arm_add_r2_1, arm_strex_r3_r2, arm_cmp_r3_0,
                     arm_branch(ne, 4, 0), arm_svc});
  fixture.code16(0x40, {0xe850, 0x2f00, 0x440a, 0xe840, 0x2300, 0x2b00,
                        thumb_branch(ne, 6, 0), 0xdf00});
  for (const bool thumb : {false, true}) {
    const auto offset = thumb ? 0x40U : 0U;
    std::vector<std::byte> bytes(thumb ? 8 * 2 : 6 * 4);
    fixture.read_code(offset, bytes);
    const auto key = thumb ? key::t32_key(code_base + offset)
                           : key::a32_key(code_base + offset);
    const auto plain =
        ::uml::cpu::arm64::jit::testing::compile_a32_linked_block(key, bytes);
    const auto tracked =
        ::uml::cpu::arm64::jit::testing::compile_a32_tracked_block(key, bytes);
    require(plain.code.guest_instructions == 5U);
    require(tracked.code.guest_instructions == plain.code.guest_instructions);
    require(plain.code.direct_memory_write_mask != 0U);
    require(tracked.code.direct_memory_write_mask ==
            plain.code.direct_memory_write_mask);
    require(tracked.guest_units == plain.guest_units);
  }
}

/* R10f: a fused run that can leave is a link target when it overwrites at
 * most two registers before its store (here r3, the load's, and r4, which `add
 * r4, r4, #1` reads as well): its rollback puts them back from copies taken
 * before the load and publishes all fifteen, so a predecessor that left its
 * registers in their hosts finds them as it left them. One that overwrites a
 * third is no link target, and its rollback publishes nothing. Each
 * predecessor stores directly, sets r4 and r9, and reaches the loop by `b` or
 * by `bx lr`; the loop is compiled first and each runs several passes, so the
 * indirect link is trained and then used. A pass whose compare holds is one
 * dispatch (the chain reaches the loop and the SVC); one whose compare fails
 * takes the exit, which ends in the one `add` the architecture has, after the
 * load that runs again, and ends in the state of the single-stepped control.
 * Mutants: the exit does not put the registers back (r4 is raised twice);
 * only a run that overwrites one register is linked to (the row finds the
 * run of two unlinked). */
void linked_run_puts_back_what_it_overwrote(unsigned long generation) {
  for (const bool three : {false, true}) {
    Fixture fixture{generation + (three ? 1U : 0U)};
    constexpr std::size_t loop_offset = 0x40;
    constexpr std::size_t direct_offset = 0;
    constexpr std::size_t indirect_offset = 0x80;
    constexpr int loop_word = loop_offset / 4;
    fixture.code32(direct_offset,
                   {0xe588'5000U,                    // str r5, [r8]
                    0xe3a0'4064U,                    // mov r4, #100
                    0xe3a0'90c8U,                    // mov r9, #200
                    arm_branch(14, 3, loop_word)});  // b the loop
    fixture.code32(indirect_offset,
                   {0xe588'5000U, 0xe3a0'4064U, 0xe3a0'90c8U,
                    0xe12f'ff1eU});                  // bx lr
    // 1: ldrex r3,[r0]; add r4,r4,#1; [add r5,r5,#1;] cmp r3,r1; bne 2f;
    // strex r12,r2,[r0]; cmp r12,#0; bne 1b; svc;
    // 2: strex r6,r7,[r0]; cmp r6,#0; bne 1b; svc
    std::vector<std::uint32_t> loop{arm_ldrex_r3, 0xe284'4001U};
    if (three)
      loop.push_back(0xe285'5001U);
    loop.push_back(arm_cmp_r3_r1);
    const auto exit_branch = loop.size();
    loop.push_back(0);
    const auto word_here = [&] {
      return loop_word + static_cast<int>(loop.size());
    };
    loop.push_back(arm_strex_r12_r2);
    loop.push_back(arm_cmp_r12_0);
    loop.push_back(arm_branch(ne, word_here(), loop_word));
    loop.push_back(arm_svc);
    const auto second = loop.size();
    loop.push_back(arm_strex_r6_r7);
    loop.push_back(arm_cmp_r6_0);
    loop.push_back(arm_branch(ne, word_here(), loop_word));
    loop.push_back(arm_svc);
    loop[exit_branch] =
        arm_branch(ne, loop_word + static_cast<int>(exit_branch),
                   loop_word + static_cast<int>(second));
    for (std::size_t index = 0; index < loop.size(); ++index)
      fixture.code32(loop_offset + index * 4U, {loop[index]});
    std::vector<std::byte> code(loop.size() * 4U);
    fixture.read_code(loop_offset, code);
    require(::uml::cpu::arm64::jit::testing::compile_a32_linked_block(
                key::a32_key(code_base + loop_offset), code)
                .code.link_target_safe == !three);

    arm64::CpuState vcpu{};
    Stepper stepper{fixture, Fixture::task(false).pc};
    const auto start = [&](std::size_t offset, std::uint32_t expected) {
      return start_state(false, offset,
                         {{1, expected}, {2, 42}, {4, 1}, {5, 0x1234}, {6, 9},
                          {7, 43}, {8, data_base + 64}, {9, 2},
                          {14, code_base + loop_offset}});
    };
    // The loop counts in r4, and in r5 when it has the third register, and a
    // round is its seven words (eight with the third register's `add`).
    const std::array<unsigned, 2> counted{4U, 5U};
    const auto counters = std::span<const unsigned>{counted}.first(three ? 2U : 1U);
    // A pass whose fused store lost its reservation went round once more and
    // is run again (a_lost_linked_pass); only a pass that holds reaches it.
    // Each attempt starts from the words as the row first wrote them.
    const auto pass = [&](std::size_t offset, bool holds, unsigned round) {
      const std::uint32_t expected = holds ? 41U : 42U;
      const LoopShape shape{counters, three ? 8U : 7U,
                            holds ? dispatches_of_a_pass(!three, round)
                                  : PassDispatches::any};
      std::optional<BlockRun> control;
      const auto native = [&] {
        vcpu = start(offset, expected);
        LinkedLoopPass seen{EngineEvent::continued, 0, {}};
        fixture.data32(0, 41);
        fixture.data32(64, 0);
        while (seen.event == EngineEvent::continued && seen.dispatches < 100U) {
          seen.event = stepper.block(vcpu);
          seen.retired += stepper.executed;
          ++seen.dispatches;
        }
        seen.cpu = vcpu;
        seen.memory = fixture.read32(0);
        seen.side = fixture.read32(64);
        if (!control) {
          fixture.data32(0, 41);
          control = run_blocks(fixture, start(offset, expected), true);
        }
        return seen;
      };
      const auto run = run_exclusive(native, [&](const LinkedLoopPass &seen) {
        return holds && a_lost_linked_pass(seen, *control, shape);
      });
      require(!run.lost, "the store was lost in every attempt");
      const auto &seen = run.result;
      const auto &cpu = seen.cpu;
      require(seen.event == EngineEvent::system_call);
      require(control->finished && cpu.registers == control->registers &&
              cpu.nzcv == control->nzcv && seen.memory == control->memory);
      require(seen.retired == control->retired);
      require(cpu.registers[4] == 101U && cpu.registers[9] == 200U);
      require(cpu.registers[3] == 41U && seen.side == 0x1234U);
      require(seen.memory == (holds ? 42U : 43U));
      if (holds)
        require(cpu.exclusive_size == 0U && cpu.exclusive_key == 0U &&
                !cpu.jit_reservation.cleared);
      require(dispatches_are(shape.dispatches, seen.dispatches));
      return seen.dispatches;
    };
    // The loop is translated first, entered on its own and taking its store.
    {
      auto cpu = start_state(false, loop_offset, {{1, 41}, {2, 42}, {7, 43}});
      fixture.data32(0, 41);
      require(fixture.run(cpu, 4096).reason == ExitReason::system_call);
    }
    for (unsigned round = 0; round < 4U; ++round) {
      for (const auto offset : {direct_offset, indirect_offset}) {
        (void)pass(offset, true, round);
        (void)pass(offset, false, round);
      }
    }
  }
}

/* What the two rows above run a pass again for is a store that lost its
 * reservation and nothing else: a pass is a loss when the loop's counters
 * are all higher than the control's by one number of rounds, up to
 * most_rounds, and nothing else of the pass differs from the control's end.
 * A pass that differs in any other observable, one that went round more than
 * most_rounds times and one that did not go round at all are no loss and are
 * run no more; a loss is run again at most exclusive_attempts times. */
void a_lost_linked_pass_is_run_again_and_nothing_else() {
  std::array<std::uint64_t, 31> control{};
  for (unsigned index = 0; index < control.size(); ++index)
    control[index] = 0x100U + index;
  const std::array<unsigned, 1> one{4U};
  const std::array<unsigned, 2> two{4U, 5U};
  const auto raised = [&](unsigned rounds, std::span<const unsigned> counters) {
    auto native = control;
    for (const auto counter : counters)
      native[counter] += rounds;
    return native;
  };
  for (unsigned rounds = 1; rounds <= most_rounds; ++rounds) {
    require(more_rounds(raised(rounds, one), control, one) == rounds);
    require(more_rounds(raised(rounds, one), control, 4U) == rounds);
    require(more_rounds(raised(rounds, two), control, two) == rounds);
  }
  require(more_rounds(control, control, one) == 0U);
  require(more_rounds(control, control, two) == 0U);
  require(more_rounds(raised(most_rounds + 1U, one), control, one) == 0U);
  require(more_rounds(raised(most_rounds + 1U, two), control, two) == 0U);
  // Fewer than the control's, in either counter.
  auto below = control;
  below[4] -= 1U;
  require(more_rounds(below, control, one) == 0U);
  below = raised(2, two);
  below[5] = control[5] - 1U;
  require(more_rounds(below, control, two) == 0U);
  // A counter that is not the loop's, or only one of two raised, or by another
  // number, or any other register different.
  require(more_rounds(raised(1, one), control, 6U) == 0U);
  require(more_rounds(raised(1, one), control, two) == 0U);
  auto unequal = raised(2, two);
  unequal[5] += 1U;
  require(more_rounds(unequal, control, two) == 0U);
  for (unsigned index = 0; index < control.size(); ++index) {
    if (index != 4U) {
      auto other = raised(1, one);
      other[index] ^= 1U;
      require(more_rounds(other, control, one) == 0U);
    }
    if (index != 4U && index != 5U) {
      auto other = raised(1, two);
      other[index] ^= 1U;
      require(more_rounds(other, control, two) == 0U);
    }
  }
  // A counter among the registers the engine keeps for itself is no counter.
  for (const unsigned counter : {15U, 16U, 30U}) {
    auto native = control;
    native[counter] += 1U;
    require(more_rounds(native, control, counter) == 0U);
  }

  BlockRun ended;
  ended.finished = true;
  ended.retired = 100U;
  ended.registers = control;
  ended.nzcv = 0x6000'0000U;
  ended.memory = 42U;
  ended.pc = 0x1234'5678U;
  const LoopShape shape_two{two, 8U, PassDispatches::any};
  const LoopShape shape_one{one, 7U, PassDispatches::any};
  LinkedLoopPass lost{EngineEvent::system_call, 1, {}, 42U, 0x1234U, 108U};
  lost.cpu.registers = raised(1, two);
  lost.cpu.nzcv = ended.nzcv;
  lost.cpu.pc = ended.pc;
  require(a_lost_linked_pass(lost, ended, shape_two));
  // The pass is the loop's with one counter, and the dispatches it took are
  // none of the shape when none is asked for.
  auto lost_one = lost;
  lost_one.cpu.registers = raised(3, one);
  lost_one.dispatches = 7;
  lost_one.retired = 100U + 3U * 7U;
  require(a_lost_linked_pass(lost_one, ended, shape_one));
  // A pass that did not go round: the store was made.
  auto stored = lost;
  stored.cpu.registers = control;
  stored.retired = ended.retired;
  require(!a_lost_linked_pass(stored, ended, shape_two));
  // The dispatches of a trained pass: one for a loop that is a link target,
  // more for one that is not, and any number before the links are trained.
  const LoopShape linked_shape{two, 8U, PassDispatches::one};
  const LoopShape unlinked_shape{two, 8U, PassDispatches::several};
  require(a_lost_linked_pass(lost, ended, linked_shape));
  require(!a_lost_linked_pass(lost, ended, unlinked_shape));
  auto lost_twice = lost;
  lost_twice.dispatches = 2;
  require(!a_lost_linked_pass(lost_twice, ended, linked_shape));
  require(a_lost_linked_pass(lost_twice, ended, unlinked_shape));
  lost_twice.dispatches = 100;
  require(!a_lost_linked_pass(lost_twice, ended, linked_shape));
  require(a_lost_linked_pass(lost_twice, ended, unlinked_shape));
  lost_twice.dispatches = 0;
  require(!a_lost_linked_pass(lost_twice, ended, linked_shape));
  require(!a_lost_linked_pass(lost_twice, ended, unlinked_shape));
  require(dispatches_of_a_pass(true, 0) == PassDispatches::any);
  require(dispatches_of_a_pass(false, 1) == PassDispatches::any);
  require(dispatches_of_a_pass(true, 2) == PassDispatches::one);
  require(dispatches_of_a_pass(true, 3) == PassDispatches::one);
  require(dispatches_of_a_pass(false, 2) == PassDispatches::several);
  require(dispatches_of_a_pass(false, 3) == PassDispatches::several);
  // Each observable of a loss, taken alone to another value.
  std::vector<LinkedLoopPass> others;
  const auto other = [&](auto change) {
    auto pass = lost;
    change(pass);
    others.push_back(std::move(pass));
  };
  other([](LinkedLoopPass &pass) { pass.event = EngineEvent::continued; });
  other([](LinkedLoopPass &pass) { pass.event = EngineEvent::breakpoint; });
  other([](LinkedLoopPass &pass) { pass.event = EngineEvent::memory_fault; });
  other([](LinkedLoopPass &pass) { pass.cpu.nzcv ^= 0x4000'0000U; });
  other([](LinkedLoopPass &pass) { pass.cpu.nzcv = 0; });
  other([](LinkedLoopPass &pass) { ++pass.cpu.pc; });
  other([](LinkedLoopPass &pass) { pass.cpu.pc = 0; });
  other([](LinkedLoopPass &pass) { ++pass.memory; });
  other([](LinkedLoopPass &pass) { --pass.memory; });
  other([](LinkedLoopPass &pass) { pass.memory = 43U; });
  other([](LinkedLoopPass &pass) { pass.side = 0; });
  other([](LinkedLoopPass &pass) { pass.side ^= 1U; });
  for (unsigned index = 0; index < control.size(); ++index)
    other([&](LinkedLoopPass &pass) { pass.cpu.registers[index] ^= 1U; });
  other([&](LinkedLoopPass &pass) { pass.cpu.registers = raised(0, two); });
  other([&](LinkedLoopPass &pass) {
    pass.cpu.registers = raised(most_rounds + 1U, two);
  });
  other([&](LinkedLoopPass &pass) { pass.cpu.registers = raised(1, one); });
  other([&](LinkedLoopPass &pass) {
    pass.cpu.registers = raised(2, two);
    pass.cpu.registers[5] = control[5] + 1U;
  });
  // The monitor the stores end: a size or a key left, or a clearing standing.
  other([](LinkedLoopPass &pass) { pass.cpu.exclusive_size = 4; });
  other([](LinkedLoopPass &pass) { pass.cpu.exclusive_size = 8; });
  other([](LinkedLoopPass &pass) { pass.cpu.exclusive_key = 1; });
  other([](LinkedLoopPass &pass) { pass.cpu.exclusive_key = ~std::uintptr_t{0}; });
  other([](LinkedLoopPass &pass) { pass.cpu.jit_reservation.cleared = true; });
  // The retired count: one word more or fewer, none of the rounds' words, the
  // control's alone, and the words of a round more than the registers say.
  other([](LinkedLoopPass &pass) { ++pass.retired; });
  other([](LinkedLoopPass &pass) { --pass.retired; });
  other([](LinkedLoopPass &pass) { pass.retired = 100U; });
  other([](LinkedLoopPass &pass) { pass.retired = 0; });
  other([](LinkedLoopPass &pass) { pass.retired += 8U; });
  for (const auto &pass : others) {
    require(!a_lost_linked_pass(pass, ended, shape_two));
    // It is the last run: not run again, and no loss.
    unsigned runs = 0;
    const auto once = run_exclusive(
        [&] { return ++runs == 1 ? pass : stored; },
        [&](const LinkedLoopPass &seen) {
          return a_lost_linked_pass(seen, ended, shape_two);
        });
    require(runs == 1 && once.attempts == 1 && !once.lost);
  }
  // The words of a round are the shape's: a pass of seven words a round is no
  // loss of a loop of eight, nor the reverse.
  require(!a_lost_linked_pass(lost, ended, {two, 7U, PassDispatches::any}));
  require(!a_lost_linked_pass(lost, ended, {two, 9U, PassDispatches::any}));
  // A control that did not finish is no control.
  auto unfinished = ended;
  unfinished.finished = false;
  require(!a_lost_linked_pass(lost, unfinished, shape_two));
  const auto is_lost = [&](const LinkedLoopPass &seen) {
    return a_lost_linked_pass(seen, ended, shape_two);
  };
  // A loss is run again, and the run that stored ends it.
  unsigned runs = 0;
  const auto retried =
      run_exclusive([&] { return ++runs < 3 ? lost : stored; }, is_lost);
  require(runs == 3 && retried.attempts == 3 && !retried.lost);
  // A store lost in every run is run exclusive_attempts times and is still a
  // loss.
  runs = 0;
  const auto never = run_exclusive([&] { ++runs; return lost; }, is_lost);
  require(runs == exclusive_attempts && never.attempts == exclusive_attempts &&
          never.lost);
}

/* The same loop in Thumb, entered by a predecessor that stores and sets r4 and
 * r9, by `b` and by `bx lr`, once the loop is translated as one fused run
 * and linked to: a pass whose compare holds is one dispatch, and one whose
 * compare fails takes the exit through the rollback, which puts back what the
 * run overwrote (r3 and r4) before the architecture's own `add` runs, and
 * ends in the state of the single-stepped control.
 * Then a guest store over the compare (a breakpoint in its place) takes the
 * translation and the links to it out of use, so that the next pass runs the
 * new code: the load, one `add` and the breakpoint, with the loaded value in
 * r3, r4 raised once, the status register as it was and the memory
 * unchanged, as single-stepping leaves them. With the compare written back
 * the passes finish as they did (the load, a block of its own while the
 * breakpoint stood, is not translated again, so the run is not fused again).
 * Mutants: the rollback does not put the registers back (r4 is raised twice
 * in a failing pass); the links are not taken out of use when the code
 * changes (the pass finishes through the old run, with no breakpoint). */
void linked_thumb_run_rolls_back_and_follows_a_code_change(
    unsigned long generation) {
  Fixture fixture{generation};
  constexpr std::size_t loop_offset = 0x100;
  constexpr std::size_t direct_offset = 0;
  constexpr std::size_t indirect_offset = 0x80;
  constexpr int loop_half = loop_offset / 2;
  constexpr std::size_t compare_offset = loop_offset + 8;
  constexpr std::uint16_t cmp_r3_r1 = 0x428b;
  constexpr std::uint16_t bkpt = 0xbe01;
  const auto branch = [](int from, int to) {
    return static_cast<std::uint16_t>(
        0xe000U | (static_cast<std::uint32_t>(to - from - 2) & 0x7ffU));
  };
  fixture.code16(direct_offset,
                 {0xf8c8, 0x5000,        // str.w r5, [r8]
                  0x2464,                // movs r4, #100
                  0xf04f, 0x09c8,        // mov.w r9, #200
                  branch(5, loop_half)});  // b the loop
  fixture.code16(indirect_offset,
                 {0xf8c8, 0x5000, 0x2464, 0xf04f, 0x09c8,
                  0x4770});              // bx lr
  // 1: ldrex r3,[r0]; add.w r4,r4,#1; cmp r3,r1; bne 2f;
  // strex r5,r2,[r0]; cmp r5,#0; bne 1b; svc;
  // 2: strex r6,r7,[r0]; cmp r6,#0; bne 1b; svc
  fixture.code16(loop_offset,
                 {0xe850, 0x3f00, 0xf104, 0x0401, cmp_r3_r1,
                  thumb_branch(ne, 5, 11), 0xe840, 0x2500, 0x2d00,
                  thumb_branch(ne, 9, 0), 0xdf00, 0xe840, 0x7600, 0x2e00,
                  thumb_branch(ne, 14, 0), 0xdf00});
  std::vector<std::byte> code(16U * 2U);
  fixture.read_code(loop_offset, code);
  require(::uml::cpu::arm64::jit::testing::compile_a32_linked_block(
              key::t32_key(code_base + loop_offset), code)
              .code.link_target_safe);

  // Two vCPUs on the one executor.
  arm64::CpuState looping{};
  arm64::CpuState stopped{};
  Stepper stepper{fixture, Fixture::task(true).pc};
  const auto start = [&](std::size_t offset, std::uint32_t expected) {
    return start_state(true, offset,
                       {{1, expected}, {2, 42}, {4, 1}, {5, 0x1234}, {6, 9},
                        {7, 43}, {8, data_base + 64}, {9, 2},
                        {14, (code_base + loop_offset) | 1U}});
  };
  const auto pass = [&](std::size_t offset, bool holds,
                        arm64::CpuState &vcpu) {
    vcpu = start(offset, holds ? 41U : 42U);
    LinkedLoopPass result{EngineEvent::continued, 0, {}};
    fixture.data32(0, 41);
    fixture.data32(64, 0);
    while (result.event == EngineEvent::continued && result.dispatches < 100U) {
      result.event = stepper.block(vcpu);
      result.retired += stepper.executed;
      ++result.dispatches;
    }
    result.cpu = vcpu;
    result.memory = fixture.read32(0);
    result.side = fixture.read32(64);
    return result;
  };
  // The loop is translated first, entered on its own and taking its store.
  {
    auto cpu = start_state(true, loop_offset, {{1, 41}, {2, 42}, {7, 43}});
    fixture.data32(0, 41);
    require(fixture.run(cpu, 4096).reason == ExitReason::system_call);
  }
  // A pass of the fused run whose store lost its reservation went round once
  // more, and is run again (a_lost_linked_pass); after the code changed
  // there is no fused run to lose.
  const auto finishes = [&](bool linked) {
    const std::array<unsigned, 1> counted{4U};
    for (unsigned round = 0; round < 4U; ++round) {
      for (const auto offset : {direct_offset, indirect_offset}) {
        for (const bool holds : {true, false}) {
          // A round of the loop is seven instructions, and the links of a pass
          // are trained from the third.
          const LoopShape shape{counted, 7U,
                                linked && holds ? dispatches_of_a_pass(true, round)
                                                : PassDispatches::any};
          std::optional<BlockRun> control;
          const auto native = [&] {
            auto seen = pass(offset, holds, looping);
            if (!control) {
              fixture.data32(0, 41);
              control =
                  run_blocks(fixture, start(offset, holds ? 41U : 42U), true);
            }
            return seen;
          };
          const auto run =
              run_exclusive(native, [&](const LinkedLoopPass &seen) {
                return linked && holds &&
                       a_lost_linked_pass(seen, *control, shape);
              });
          require(!run.lost, "the store was lost in every attempt");
          const auto &result = run.result;
          require(result.event == EngineEvent::system_call);
          require(result.cpu.registers[3] == 41U &&
                  result.cpu.registers[4] == 101U &&
                  result.cpu.registers[9] == 200U);
          require(result.memory == (holds ? 42U : 43U) && result.side == 0x1234U);
          require(dispatches_are(shape.dispatches, result.dispatches));
          require(control->finished &&
                  result.cpu.registers == control->registers &&
                  result.cpu.nzcv == control->nzcv &&
                  result.memory == control->memory);
          require(result.retired == control->retired);
          if (linked && holds)
            require(result.cpu.exclusive_size == 0U &&
                    result.cpu.exclusive_key == 0U &&
                    !result.cpu.jit_reservation.cleared);
        }
      }
    }
  };
  finishes(true);

  fixture.code16(compare_offset, {bkpt});
  for (const auto offset : {direct_offset, indirect_offset}) {
    const auto result = pass(offset, true, stopped);
    require(result.event == EngineEvent::breakpoint);
    // The control: every instruction a dispatch of its own, on the same code.
    const auto memory = fixture.read32(0);
    fixture.data32(0, 41);
    const auto control = run_blocks(fixture, start(offset, 41U), true);
    require(!control.finished);
    require(result.cpu.registers == control.registers &&
            result.cpu.nzcv == control.nzcv && result.cpu.pc == control.pc &&
            memory == control.memory);
    require(result.cpu.pc == key::t32_key(code_base + compare_offset));
    require(result.cpu.registers[3] == 41U && result.cpu.registers[4] == 101U);
    require(result.cpu.registers[5] == 0x1234U && memory == 41U);
  }

  fixture.code16(compare_offset, {cmp_r3_r1});
  finishes(false);
}

/* A fused run with no exit that leaves it has nothing to put back, so a
 * predecessor links to it and the registers and flags it left reach it: `mov
 * r4; mov r9; cmp r6, r6; b loop` into an atomic add of the carry. After the
 * first pass the whole pass is one dispatch, the add is exact (the carry is
 * the predecessor's), and the predecessor's registers are intact. The run in
 * Thumb is a link target too.
 * Mutant: a fused run is never a link target, so the chain ends at the
 * predecessor and the pass takes two dispatches. */
void fused_run_without_an_exit_is_a_link_target(unsigned long generation) {
  Fixture fixture{generation};
  constexpr std::size_t loop_offset = 0x40;
  constexpr int loop_word = loop_offset / 4;
  fixture.code32(0, {0xe3a0'4064U,  // mov r4, #100
                     0xe3a0'90c8U,  // mov r9, #200
                     0xe156'0006U,  // cmp r6, r6 (the carry is set)
                     arm_branch(14, 3, loop_word)});
  fixture.code32(loop_offset,
                 {arm_ldrex_r2, 0xe2a2'2000U /* adc r2, r2, #0 */,
                  arm_strex_r3_r2, arm_cmp_r3_0,
                  arm_branch(ne, loop_word + 4, loop_word), arm_svc});
  fixture.code16(0x80, {0xe850, 0x2f00, 0x3201, 0xe840, 0x2300, 0x2b00,
                        thumb_branch(ne, 6, 0), 0xdf00});
  const auto linkable = [&](std::size_t offset, std::size_t units,
                            bool thumb) {
    std::vector<std::byte> code(units * (thumb ? 2 : 4));
    fixture.read_code(offset, code);
    const auto key = thumb ? key::t32_key(code_base + offset)
                           : key::a32_key(code_base + offset);
    return ::uml::cpu::arm64::jit::testing::compile_a32_linked_block(key, code)
        .code.link_target_safe;
  };
  require(linkable(loop_offset, 6, false));
  require(linkable(0x80, 8, true));

  arm64::CpuState cpu{};
  Stepper stepper{fixture, Fixture::task(false).pc};
  for (unsigned pass = 0; pass < 6U; ++pass) {
    fixture.data32(0, 40);
    cpu = Fixture::task(false);
    cpu.registers[0] = data_base;
    cpu.registers[4] = 1;
    cpu.registers[9] = 2;
    unsigned dispatches = 0;
    auto event = EngineEvent::continued;
    while (event == EngineEvent::continued && dispatches < 100U) {
      event = stepper.block(cpu);
      ++dispatches;
    }
    require(event == EngineEvent::system_call);
    require(fixture.read32(0) == 41U && cpu.registers[2] == 41U &&
            cpu.registers[3] == 0U);
    require(cpu.registers[4] == 100U && cpu.registers[9] == 200U);
    if (pass >= 2U)
      require(dispatches == 1U);
  }
}

/* Every dispatch holds the store publication, so a chain that begins at a
 * block without stores runs on into one with stores: `mov; b` into a loop that
 * stores. Once both are translated and linked, the whole pass is one dispatch.
 * Mutant: a dispatch holds the publication only for a block that has stores,
 * so the entry block's chain cannot link to the loop and ends after two
 * instructions. */
void store_free_entry_chains_into_stores(unsigned long generation) {
  Fixture fixture{generation};
  constexpr std::size_t loop_offset = 0x100;
  constexpr int loop_word = loop_offset / 4;
  fixture.code32(0, {0xe3a0'1005U, // mov r1, #5
                     arm_branch(14, 1, loop_word)});
  fixture.code32(loop_offset,
                 {0xe580'1000U,  // str r1, [r0]
                  0xe254'4001U,  // subs r4, r4, #1
                  arm_branch(ne, loop_word + 2, loop_word), arm_svc});
  arm64::CpuState cpu{};
  Stepper stepper{fixture, Fixture::task(false).pc};
  const auto pass = [&] {
    cpu = Fixture::task(false);
    cpu.registers[0] = data_base;
    cpu.registers[4] = 20;
    unsigned dispatches = 0;
    auto event = EngineEvent::continued;
    while (event == EngineEvent::continued && dispatches < 100U) {
      event = stepper.block(cpu);
      ++dispatches;
    }
    require(event == EngineEvent::system_call);
    require(cpu.registers[4] == 0U && fixture.read32(0) == 5U);
    return dispatches;
  };
  require(pass() >= 2U); // both blocks are translated on the way
  for (unsigned round = 0; round < 3U; ++round) {
    fixture.data32(0, 0);
    require(pass() == 1U);
  }
}

/* The same chain while another vCPU holds a reservation on the word it
 * stores to: the dispatch begins at the block without stores, which then runs
 * a chain that does not link to the block with stores, so the store runs as
 * its tracked-store variant and ends the holder's reservation. Its
 * store-exclusive fails and writes nothing.
 * Mutant: the chain of a block without stores links to the untracked block
 * while a reservation is held; the store is not recorded and the holder's
 * store-exclusive succeeds. */
void store_free_entry_under_a_reservation_tracks_the_store(
    unsigned long generation) {
  Fixture fixture{generation};
  constexpr std::size_t loop_offset = 0x100;
  constexpr int loop_word = loop_offset / 4;
  constexpr std::size_t holder_offset = 0x200;
  fixture.code32(0, {0xe3a0'1005U, // mov r1, #5
                     arm_branch(14, 1, loop_word)});
  fixture.code32(loop_offset, {0xe588'1000U, arm_svc}); // str r1, [r8]
  fixture.code32(holder_offset, {0xe198'4f9fU,          // ldrex r4, [r8]
                                 0xe598'5000U,          // ldr r5, [r8]
                                 arm_svc});
  constexpr std::size_t store_offset = 0x300;
  fixture.code32(store_offset, {0xe188'3f96U,           // strex r3, r6, [r8]
                                arm_svc});
  fixture.data32(64, 9);
  arm64::CpuState writer_cpu{};
  Stepper writer{fixture, Fixture::task(false).pc};
  const auto write_once = [&] {
    auto &cpu = writer_cpu;
    cpu = Fixture::task(false);
    cpu.registers[8] = data_base + 64U;
    for (unsigned dispatch = 0; dispatch < 10U; ++dispatch)
      if (writer.block(cpu) == EngineEvent::system_call)
        return;
    require(false);
  };
  // Without a reservation the two blocks are translated and linked.
  for (unsigned round = 0; round < 3U; ++round)
    write_once();
  // The store writes the value the word holds, which ends a reservation all
  // the same, so only the store's record can tell the holder.
  require(fixture.read32(64) == 5U);

  auto holder = Fixture::task(false, holder_offset);
  holder.registers[8] = data_base + 64U;
  holder.registers[6] = 0x77;
  Stepper holding{fixture, holder.pc};
  require(holding.block(holder) == EngineEvent::continued);
  require(holding.executed == 1U && holder.exclusive_size == 4U);
  write_once();
  require(fixture.read32(64) == 5U);
  holder.pc = key::a32_key(code_base + store_offset);
  const auto stored = holding.block(holder);
  require(stored == EngineEvent::continued ||
          stored == EngineEvent::system_call);
  require(holder.registers[3] == 1U && fixture.read32(64) == 5U);
}

/* The helper of a load-exclusive the block hands back waits for every other
 * vCPU's open store publication, so it must not run inside one of its own: two
 * vCPUs in that state wait for each other for good. Another vCPU holds a
 * publication open while a vCPU runs a block with a load-exclusive; once the
 * helper is at the gate, the vCPU's own publication has ended.
 * Mutant: a block without stores runs the helper inside the dispatch's
 * publication, which the other vCPU finds open while the helper waits. */
void exclusive_helper_waits_outside_the_publication(unsigned long generation) {
  Fixture fixture{generation};
  fixture.code32(0, {0xe198'4f9fU,  // ldrex r4, [r8]
                     0xe598'5000U,  // ldr r5, [r8]
                     arm_svc});
  fixture.data32(64, 7);
  using ::uml::cpu::arm64::JitBlockPublication;
  using ::uml::cpu::arm64::JitStoreParticipant;
  JitStoreParticipant other;
  ::uml::cpu::arm64::register_jit_store_participant(other);
  std::atomic<bool> go{false};
  std::atomic<bool> loaded{false};
  BigThread worker{[&] {
    auto cpu = Fixture::task(false);
    cpu.registers[8] = data_base + 64U;
    Stepper stepper{fixture, cpu.pc};
    while (!go.load())
      std::this_thread::yield();
    require(stepper.block(cpu) == EngineEvent::continued);
    require(stepper.executed == 1U && cpu.exclusive_size == 4U &&
            cpu.registers[4] == 7U);
    loaded = true;
  }};
  bool open_at_the_gate = false;
  {
    JitBlockPublication publication{other};
    go = true;
    // The helper announces itself at the gate, and waits for `other`.
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds{20};
    while (::uml::cpu::arm64::jit_exclusive_operation_phase.load() == 0U &&
           !loaded.load() && std::chrono::steady_clock::now() < deadline)
      std::this_thread::yield();
    require(!loaded.load());
    require(::uml::cpu::arm64::jit_exclusive_operation_phase.load() != 0U);
    open_at_the_gate = ::uml::cpu::arm64::has_published_jit_store(&other);
  }
  worker.join();
  ::uml::cpu::arm64::unregister_jit_store_participant(other);
  require(loaded.load());
  require(!open_at_the_gate);
}

/* The words that bring a linked run its registers in the hosts: a store, two
 * moves, then a jump to the loop by `b` (at `direct`) or by `bx r10` (at
 * `indirect`, r10 naming the loop: the loops below overwrite lr and sp). */
void put_predecessors(Fixture &fixture, bool thumb, std::size_t direct,
                      std::size_t indirect, std::size_t loop) {
  if (thumb) {
    const int loop_half = static_cast<int>(loop / 2);
    fixture.code16(direct,
                   {0xf8c8, 0x5000,  // str.w r5, [r8]
                    0x2464,          // movs r4, #100
                    0xf04f, 0x09c8,  // mov.w r9, #200
                    static_cast<std::uint16_t>(
                        0xe000U | (static_cast<std::uint32_t>(
                                       loop_half - static_cast<int>(direct / 2) -
                                       5 - 2) &
                                   0x7ffU))});  // b the loop
    fixture.code16(indirect, {0xf8c8, 0x5000, 0x2464, 0xf04f, 0x09c8,
                              0x4750});  // bx r10
    return;
  }
  fixture.code32(direct,
                 {0xe588'5000U, 0xe3a0'4064U, 0xe3a0'90c8U,
                  arm_branch(14, static_cast<int>(direct / 4) + 3,
                             static_cast<int>(loop / 4))});
  fixture.code32(indirect, {0xe588'5000U, 0xe3a0'4064U, 0xe3a0'90c8U,
                            0xe12f'ff1aU});  // bx r10
}

/* The compare-and-swap loop of the linked rows in A32, `1: ldr; [add r4, r4,
 * #1;] cmp; bne 2f; store; cmp status, #0; bne 1b; svc; 2: store2; cmp
 * status2, #0; bne 1b; svc`, with the words of a form. */
[[nodiscard]] std::vector<std::uint32_t>
arm_linked_loop(std::uint32_t load, std::uint32_t middle,
                std::uint32_t compare,
                std::uint32_t store, std::uint32_t store_status,
                std::uint32_t store2, std::uint32_t status2) {
  std::vector<std::uint32_t> words{load};
  if (middle != 0U)
    words.push_back(middle);
  words.push_back(compare);
  const auto exit_at = words.size();
  words.push_back(0);
  words.push_back(store);
  words.push_back(store_status);
  words.push_back(0);
  const auto retry1 = words.size() - 1U;
  words.push_back(arm_svc);
  const auto second = words.size();
  words.push_back(store2);
  words.push_back(status2);
  words.push_back(0);
  const auto retry2 = words.size() - 1U;
  words.push_back(arm_svc);
  words[exit_at] = arm_branch(ne, static_cast<int>(exit_at),
                              static_cast<int>(second));
  words[retry1] = arm_branch(ne, static_cast<int>(retry1), 0);
  words[retry2] = arm_branch(ne, static_cast<int>(retry2), 0);
  return words;
}

/* The same in T32, from halfwords with their indexes patched. */
[[nodiscard]] std::vector<std::uint16_t>
thumb_linked_loop(std::vector<std::uint16_t> load,
                  std::vector<std::uint16_t> middle,
                  std::vector<std::uint16_t> compare,
                  std::vector<std::uint16_t> store,
                  std::vector<std::uint16_t> store_status,
                  std::vector<std::uint16_t> store2,
                  std::vector<std::uint16_t> status2) {
  std::vector<std::uint16_t> halves = std::move(load);
  halves.insert(halves.end(), middle.begin(), middle.end());
  halves.insert(halves.end(), compare.begin(), compare.end());
  const auto exit_at = halves.size();
  halves.push_back(0);
  halves.insert(halves.end(), store.begin(), store.end());
  halves.insert(halves.end(), store_status.begin(), store_status.end());
  halves.push_back(0);
  const auto retry1 = halves.size() - 1U;
  halves.push_back(0xdf00);
  const auto second = halves.size();
  halves.insert(halves.end(), store2.begin(), store2.end());
  halves.insert(halves.end(), status2.begin(), status2.end());
  halves.push_back(0);
  const auto retry2 = halves.size() - 1U;
  halves.push_back(0xdf00);
  halves[exit_at] = thumb_branch(ne, static_cast<int>(exit_at),
                                 static_cast<int>(second));
  halves[retry1] = thumb_branch(ne, static_cast<int>(retry1), 0);
  halves[retry2] = thumb_branch(ne, static_cast<int>(retry2), 0);
  return halves;
}

/* One pass of the predecessor into the loop on a native stepper and, as the
 * control, on single-stepping from the same memory: the dispatches the native
 * pass took, and the states. */
struct LinkedPass final {
  EngineEvent event{};
  unsigned dispatches{};
  arm64::CpuState cpu{};
  std::uint32_t low{};
  std::uint32_t high{};
  std::uint32_t side{};
};

[[nodiscard]] LinkedPass linked_pass(Fixture &fixture, Stepper &stepper,
                                     arm64::CpuState cpu, std::uint32_t low,
                                     std::uint32_t high) {
  fixture.data32(0, low);
  fixture.data32(4, high);
  fixture.data32(64, 0);
  LinkedPass pass{EngineEvent::continued, 0, cpu};
  while (pass.event == EngineEvent::continued && pass.dispatches < 100U) {
    pass.event = stepper.block(pass.cpu);
    ++pass.dispatches;
  }
  pass.low = fixture.read32(0);
  pass.high = fixture.read32(4);
  pass.side = fixture.read32(64);
  return pass;
}

/* A fused run that a predecessor links to and that rolls back two registers,
 * by form: the doubleword load (r2 and r3; r12 and sp in A32, r2 and lr in
 * T32), a word load into lr with `add r4, r4, #1` beside it, and a word load
 * into r3 with an add to lr or sp (A32) or lr (T32) beside it. A pass whose
 * compare holds is one dispatch once the chain is linked; one whose compare
 * fails takes the rollback, which puts both registers back from the copies
 * taken before the load and publishes all fifteen, and ends in the state of
 * the single-stepped control: registers, flags and both words of memory. The
 * predecessors keep r4 and r9 in their hosts, so a restore that misses a
 * register, or puts one in the wrong host (sp and lr are the last two of the
 * fifteen), shows in the state. The load's own registers are written again
 * when the load runs once more, so the adds are what the row sees put back.
 * A pass whose host store failed and went round once more is run again (see
 * more_rounds).
 * Mutant: the second of the two registers is restored into the host of r9. */
void linked_run_rolls_back_two_registers(unsigned long generation) {
  struct Form final {
    const char *name;
    bool thumb;
    bool pair;
    std::vector<std::uint32_t> arm;
    std::vector<std::uint16_t> halves;
    /* The register the form's add counts the passes in; 15 for the
     * doubleword forms, which add nothing, so a pass that went round once
     * more leaves no trace in the state. */
    unsigned counter;
  };
  constexpr std::uint32_t strexd_r4 = 0xe1a0'4f96U;   // strexd r4, r6, r7, [r0]
  constexpr std::uint32_t cmp_r4_0 = 0xe354'0000U;
  constexpr std::uint32_t strex_r12 = 0xe180'cf92U;   // strex r12, r2, [r0]
  constexpr std::uint32_t strex_r6 = 0xe180'6f97U;    // strex r6, r7, [r0]
  std::vector<Form> forms;
  forms.push_back({"A32 ldrexd r2, r3", false, true,
                   arm_linked_loop(0xe1b0'2f9fU, 0U, 0xe152'0001U, strexd_r4,
                                   cmp_r4_0, strexd_r4, cmp_r4_0),
                   {}, 15U});
  forms.push_back({"A32 ldrexd r12, sp", false, true,
                   arm_linked_loop(0xe1b0'cf9fU, 0U, 0xe15c'0001U, strexd_r4,
                                   cmp_r4_0, strexd_r4, cmp_r4_0),
                   {}, 15U});
  forms.push_back({"A32 ldrex lr, add r4", false, false,
                   arm_linked_loop(0xe190'ef9fU, 0xe284'4001U, 0xe15e'0001U, strex_r12,
                                   arm_cmp_r12_0, strex_r6, arm_cmp_r6_0),
                   {}, 4U});
  forms.push_back({"A32 ldrex r3, add lr", false, false,
                   arm_linked_loop(arm_ldrex_r3, 0xe28e'e001U, arm_cmp_r3_r1,
                                   strex_r12, arm_cmp_r12_0, strex_r6,
                                   arm_cmp_r6_0),
                   {}, 14U});
  forms.push_back({"A32 ldrex r3, add sp", false, false,
                   arm_linked_loop(arm_ldrex_r3, 0xe28d'd001U, arm_cmp_r3_r1,
                                   strex_r12, arm_cmp_r12_0, strex_r6,
                                   arm_cmp_r6_0),
                   {}, 13U});
  forms.push_back({"T32 ldrexd r2, lr", true, true, {},
                   thumb_linked_loop({0xe8d0, 0x2e7f}, {}, {0x428a},
                                     {0xe8c0, 0x6774}, {0x2c00},
                                     {0xe8c0, 0x6774}, {0x2c00}),
                   15U});
  forms.push_back({"T32 ldrex lr, adds r4", true, false, {},
                   thumb_linked_loop({0xe850, 0xef00}, {0x3401}, {0x458e},
                                     {0xe840, 0x2c00}, {0xf1bc, 0x0f00},
                                     {0xe840, 0x7600}, {0x2e00}),
                   4U});
  forms.push_back({"T32 ldrex r3, add.w lr", true, false, {},
                   thumb_linked_loop({0xe850, 0x3f00}, {0xf10e, 0x0e01},
                                     {0x428b}, {0xe840, 0x2c00},
                                     {0xf1bc, 0x0f00}, {0xe840, 0x7600},
                                     {0x2e00}),
                   14U});
  unsigned long id = generation;
  for (const auto &form : forms) {
    Fixture fixture{id++};
    constexpr std::size_t loop_offset = 0x100;
    constexpr std::size_t direct_offset = 0;
    constexpr std::size_t indirect_offset = 0x80;
    put_predecessors(fixture, form.thumb, direct_offset, indirect_offset,
                     loop_offset);
    std::size_t size;
    if (form.thumb) {
      size = form.halves.size() * 2U;
      for (std::size_t index = 0; index < form.halves.size(); ++index)
        fixture.code16(loop_offset + index * 2U, {form.halves[index]});
    } else {
      size = form.arm.size() * 4U;
      for (std::size_t index = 0; index < form.arm.size(); ++index)
        fixture.code32(loop_offset + index * 4U, {form.arm[index]});
    }
    std::vector<std::byte> code(size);
    fixture.read_code(loop_offset, code);
    const auto loop_key =
        form.thumb ? key::t32_key(code_base + loop_offset)
                   : key::a32_key(code_base + loop_offset);
    const auto compiled =
        ::uml::cpu::arm64::jit::testing::compile_a32_linked_block(loop_key, code);
    if (!compiled.code.link_target_safe ||
        compiled.code.guest_instructions < (form.pair ? 6U : 7U)) {
      std::fprintf(stderr, "%s: the loop is not one fused run a block links to\n",
                   form.name);
      std::abort();
    }
    const auto start = [&](std::size_t offset, std::uint32_t expected) {
      return start_state(
          form.thumb, offset,
          {{1, expected}, {2, 42}, {4, 1}, {5, 0x1234}, {6, 9}, {7, 43},
           {8, data_base + 64}, {9, 2},
           {10, (code_base + loop_offset) | (form.thumb ? 1U : 0U)}});
    };
    Stepper stepper{fixture, Fixture::task(form.thumb).pc};
    // The loop is translated first, entered on its own and taking its store.
    {
      auto cpu = start_state(form.thumb, loop_offset,
                             {{1, 41}, {2, 42}, {6, 9}, {7, 43}});
      fixture.data32(0, 41);
      fixture.data32(4, 7);
      require(fixture.run(cpu, 4096).reason == ExitReason::system_call);
    }
    for (unsigned round = 0; round < 4U; ++round) {
      for (const auto offset : {direct_offset, indirect_offset}) {
        for (const bool holds : {true, false}) {
          Stepper control{fixture, Fixture::task(form.thumb).pc};
          control.executor.set_single_step(true);
          const auto semantic = linked_pass(fixture, control,
                                            start(offset, holds ? 41U : 42U), 41, 7);
          // A pass whose host store failed went round once more, which the
          // control has not, and the counter of the form shows it (see
          // more_rounds): such a pass is run again.
          LinkedPass native;
          for (unsigned attempt = 0; attempt < most_rounds; ++attempt) {
            native = linked_pass(fixture, stepper,
                                 start(offset, holds ? 41U : 42U), 41, 7);
            if (native.event != EngineEvent::system_call) {
              std::fprintf(stderr, "%s: the pass did not reach the SVC (%d)\n",
                           form.name, static_cast<int>(native.event));
              std::abort();
            }
            const auto more = more_rounds(native.cpu.registers,
                                          semantic.cpu.registers, form.counter);
            if (more == 0U || native.cpu.nzcv != semantic.cpu.nzcv ||
                native.low != semantic.low || native.high != semantic.high ||
                native.side != semantic.side)
              break;
          }
          if (native.cpu.registers != semantic.cpu.registers ||
              native.cpu.nzcv != semantic.cpu.nzcv ||
              native.low != semantic.low || native.high != semantic.high ||
              native.side != semantic.side || native.side != 0x1234U) {
            std::fprintf(stderr,
                         "%s (%s, %s, round %u): the state differs from the "
                         "single-stepped control\n",
                         form.name, offset == direct_offset ? "b" : "bx",
                         holds ? "holds" : "fails", round);
            for (unsigned index = 0; index < 15U; ++index)
              if (native.cpu.registers[index] != semantic.cpu.registers[index])
                std::fprintf(stderr, "  r%u: %llx, control %llx\n", index,
                             static_cast<unsigned long long>(
                                 native.cpu.registers[index]),
                             static_cast<unsigned long long>(
                                 semantic.cpu.registers[index]));
            std::abort();
          }
          if (holds && round >= 2U && native.dispatches != 1U) {
            std::fprintf(stderr, "%s: a pass that holds took %u dispatches\n",
                         form.name, native.dispatches);
            std::abort();
          }
        }
      }
    }
  }
}

/* A fused run that a predecessor links to, on a page that is read-only: the
 * run does not start (the store's translation for write fails first, so the
 * block leaves for the exclusive helper before anything is written), the
 * instructions run one at a time as the semantic path runs them, and the
 * store faults with the registers the predecessor left in the hosts, written
 * back as the control has them: the load, the `add`, the flags, the
 * instructions retired and the fault's address and access.
 * The chain is followed from the second pass on: the predecessor and the
 * run's block start are one dispatch, which leaves for the helper. Each pass
 * of the control is its own executor, and the native executor's reservation
 * (left open by the store that faulted) is ended by a CLREX, or the next
 * dispatches would track stores and not chain.
 * Mutant: the exit to the exclusive helper of a linked run publishes no
 * register, so the predecessor's r4 and r9 are lost. */
void linked_cas_on_a_read_only_page(unsigned long generation) {
  Fixture fixture{generation};
  fixture.map_code_alias(0xffff'0000U);
  // The kernel's page of helpers is readable and not writable; its word is
  // zero, so the compare against r1 = 0 holds and the store is what faults.
  constexpr std::uint32_t read_only = 0xffff'0800U;
  constexpr std::size_t loop_offset = 0x40;
  constexpr std::size_t direct_offset = 0;
  constexpr std::size_t indirect_offset = 0x80;
  put_predecessors(fixture, false, direct_offset, indirect_offset, loop_offset);
  const auto loop =
      arm_linked_loop(arm_ldrex_r3, 0xe284'4001U, arm_cmp_r3_r1, arm_strex_r12_r2,
                      arm_cmp_r12_0, arm_strex_r6_r7, arm_cmp_r6_0);
  for (std::size_t index = 0; index < loop.size(); ++index)
    fixture.code32(loop_offset + index * 4U, {loop[index]});
  std::vector<std::byte> code(loop.size() * 4U);
  fixture.read_code(loop_offset, code);
  require(::uml::cpu::arm64::jit::testing::compile_a32_linked_block(
              key::a32_key(code_base + loop_offset), code)
              .code.link_target_safe);

  constexpr std::size_t clrex_offset = 0x1c0;
  fixture.code32(clrex_offset, {arm_clrex, arm_svc});
  Stepper native{fixture, Fixture::task(false).pc};
  const auto start = [&](std::size_t offset) {
    return start_state(false, offset,
                       {{0, read_only}, {1, 0}, {2, 42}, {4, 1}, {5, 0x1234},
                        {6, 9}, {7, 43}, {8, data_base + 64}, {9, 2},
                        {10, code_base + loop_offset}});
  };
  // The loop is translated first, entered on its own and taking its store.
  {
    auto cpu = start_state(false, loop_offset, {{1, 41}, {2, 42}, {7, 43}});
    fixture.data32(0, 41);
    require(fixture.run(cpu, 4096).reason == ExitReason::system_call);
  }
  for (unsigned round = 0; round < 4U; ++round) {
    for (const auto offset : {direct_offset, indirect_offset}) {
      fixture.data32(64, 0);
      const auto fused = run_outcome(fixture, native, start(offset), 0, 0,
                                     nullptr, clrex_offset);
      const auto side = fixture.read32(64);
      fixture.data32(64, 0);
      Stepper control{fixture, Fixture::task(false).pc};
      control.executor.set_single_step(true);
      const auto semantic = run_outcome(fixture, control, start(offset), 0);
      require(!semantic.finished && semantic.event == EngineEvent::memory_fault);
      require(semantic.fault_address == read_only && !semantic.fault_alignment);
      // The load read the page: it is the store that faulted, a write.
      require(semantic.fault_access == ::uml::memory::Access::write);
      require(side == 0x1234U && fixture.read32(64) == 0x1234U);
      // The reservation after a store that faulted is not the architecture's
      // to say (see cas_faults_match_semantic), so it is not compared.
      require(fused.registers == semantic.registers && fused.pc == semantic.pc &&
              fused.nzcv == semantic.nzcv && fused.memory == semantic.memory &&
              fused.retired == semantic.retired && fused.event == semantic.event &&
              fused.fault_address == semantic.fault_address &&
              fused.fault_alignment == semantic.fault_alignment &&
              fused.fault_access == semantic.fault_access);
      require(fused.registers[4] == 101U && fused.registers[9] == 200U);
    }
  }
}

/* A fused run that a predecessor links to, left by each of its exits, in A32
 * and in T32: the compare holds (the run's own end) and fails (the rollback),
 * an address the run cannot start on, which is not aligned, not mapped or
 * not writable and sends the block to the exclusive helper, and a page that
 * is writable and not readable, where the write's probe passes and the
 * load's own read faults (the run's direct fault exit). Both of a
 * translation's exits publish the fifteen registers through its one
 * write-back, and the block of each ISA is reached from two predecessors that
 * keep r4 and r9 in their hosts. Every pass ends in the state of the
 * single-stepped control: registers, flags, the word, the instructions
 * retired and the fault, but for a pass whose host store failed and went round
 * once more (see more_rounds), which is run again. Each native pass is
 * followed by a CLREX when a store that faulted left the reservation open, or
 * the next dispatches would track the stores and not chain.
 * Mutants: the exit to the exclusive helper of a T32 run publishes no
 * register; the direct fault exit of a T32 run publishes none. */
void linked_run_leaves_by_every_exit(unsigned long generation) {
  struct Access final {
    const char *name;
    std::uint32_t address;
    std::uint32_t expected;
    /* Whether it faults, and in which direction: the load's read, or the
     * store's write. */
    bool faults;
    bool write;
  };
  // The kernel's page of helpers is readable and not writable and its word is
  // zero, so against zero the compare holds and the store is what faults.
  constexpr std::uint32_t read_only = 0xffff'0800U;
  constexpr std::uint32_t write_only = 0x5300'0000U;
  const Access accesses[] = {{"holds", data_base, 41U, false, false},
                             {"fails", data_base, 42U, false, false},
                             {"unaligned", data_base + 2U, 41U, true, false},
                             {"unmapped", 0x6000'0000U, 41U, true, false},
                             {"read-only", read_only, 0U, true, true},
                             {"write-only", write_only, 41U, true, false}};
  constexpr std::size_t loop_offset = 0x100;
  constexpr std::size_t direct_offset = 0;
  constexpr std::size_t indirect_offset = 0x80;
  constexpr std::size_t clrex_offset = 0x1c0;
  // The instructions of one pass of the loop, whichever store it ends in: the
  // load, the add, the compare, the branch, the store, the compare of its
  // status and the branch back.
  constexpr std::size_t loop_pass = 7;
  unsigned long id = generation;
  for (const bool thumb : {false, true}) {
    Fixture fixture{id++};
    fixture.map_code_alias(0xffff'0000U);
    fixture.map_write_only_alias(write_only, 0);
    put_predecessors(fixture, thumb, direct_offset, indirect_offset,
                     loop_offset);
    std::size_t size;
    if (thumb) {
      const auto halves = thumb_linked_loop(
          {0xe850, 0x3f00}, {0x3401}, {0x428b}, {0xe840, 0x2c00},
          {0xf1bc, 0x0f00}, {0xe840, 0x7600}, {0x2e00});
      size = halves.size() * 2U;
      for (std::size_t index = 0; index < halves.size(); ++index)
        fixture.code16(loop_offset + index * 2U, {halves[index]});
    } else {
      const auto words = arm_linked_loop(
          arm_ldrex_r3, 0xe284'4001U, arm_cmp_r3_r1, arm_strex_r12_r2,
          arm_cmp_r12_0, arm_strex_r6_r7, arm_cmp_r6_0);
      size = words.size() * 4U;
      for (std::size_t index = 0; index < words.size(); ++index)
        fixture.code32(loop_offset + index * 4U, {words[index]});
    }
    fixture.code32(clrex_offset, {arm_clrex, arm_svc});
    std::vector<std::byte> code(size);
    fixture.read_code(loop_offset, code);
    const auto loop_key = thumb ? key::t32_key(code_base + loop_offset)
                                : key::a32_key(code_base + loop_offset);
    const auto compiled =
        ::uml::cpu::arm64::jit::testing::compile_a32_linked_block(loop_key, code);
    require(compiled.code.link_target_safe && compiled.code.guest_instructions >= 7U);
    const auto start = [&](std::size_t offset, const Access &access) {
      return start_state(
          thumb, offset,
          {{0, access.address}, {1, access.expected}, {2, 42}, {4, 1},
           {5, 0x1234}, {6, 9}, {7, 43}, {8, data_base + 64}, {9, 2},
           {10, (code_base + loop_offset) | (thumb ? 1U : 0U)}});
    };
    Stepper native{fixture, Fixture::task(thumb).pc};
    // The loop is translated first, entered on its own and taking its store.
    {
      auto cpu = start_state(thumb, loop_offset, {{1, 41}, {2, 42}, {7, 43}});
      fixture.data32(0, 41);
      require(fixture.run(cpu, 4096).reason == ExitReason::system_call);
    }
    for (unsigned round = 0; round < 3U; ++round) {
      for (const auto &access : accesses) {
        for (const auto offset : {direct_offset, indirect_offset}) {
          std::uint32_t side = 0;
          const auto native_pass = [&] {
            fixture.data32(64, 0);
            auto pass = run_outcome(fixture, native, start(offset, access), 41,
                                    0, nullptr, clrex_offset);
            side = fixture.read32(64);
            return pass;
          };
          auto fused = native_pass();
          fixture.data32(64, 0);
          Stepper control{fixture, Fixture::task(thumb).pc};
          control.executor.set_single_step(true);
          const auto semantic =
              run_outcome(fixture, control, start(offset, access), 41);
          // A pass whose host store failed once went round once more, which
          // the control has not (see more_rounds); one that faults has no
          // store to fail. Its count of passes is the loop's r4.
          for (unsigned attempt = 1; attempt < most_rounds && !access.faults;
               ++attempt) {
            const auto more =
                more_rounds(fused.registers, semantic.registers, 4U);
            auto expected = semantic;
            expected.registers[4] += more;
            expected.retired += more * loop_pass;
            if (more == 0U || !fused.same_state(expected))
              break;
            fused = native_pass();
          }
          // The reservation after a store that faulted is not the
          // architecture's to say, so it is not compared.
          const bool same =
              fused.registers == semantic.registers && fused.pc == semantic.pc &&
              fused.nzcv == semantic.nzcv && fused.memory == semantic.memory &&
              fused.retired == semantic.retired && fused.event == semantic.event &&
              fused.fault_address == semantic.fault_address &&
              fused.fault_alignment == semantic.fault_alignment &&
              fused.fault_access == semantic.fault_access;
          const auto direction = access.write ? ::uml::memory::Access::write
                                              : ::uml::memory::Access::read;
          require(semantic.finished != access.faults &&
                  (!access.faults || semantic.fault_access == direction));
          if (!same || side != 0x1234U || fused.registers[9] != 200U) {
            std::fprintf(stderr,
                         "%s %s (%s, round %u): the state differs from the "
                         "single-stepped control (r4 %llu, control %llu; r9 "
                         "%llu; retired %zu, control %zu; side %x)\n",
                         thumb ? "T32" : "A32", access.name,
                         offset == direct_offset ? "b" : "bx", round,
                         static_cast<unsigned long long>(fused.registers[4]),
                         static_cast<unsigned long long>(semantic.registers[4]),
                         static_cast<unsigned long long>(fused.registers[9]),
                         fused.retired, semantic.retired, side);
            std::abort();
          }
        }
      }
    }
  }
}

} // namespace

/* A 64-bit counter two threads increment with LDREXD, ADDS, ADC, STREXD, and
 * a third that reads it with LDREXD and CLREX: the host monitor holds the
 * doubleword whole, so no increment is lost, and a read never sees the low
 * word of one value with the high word of another across the carry. */
void two_threads_count_a_doubleword(unsigned long generation) {
  Fixture fixture{generation};
  fixture.code32(0, {arm_ldrexd_r2_r3, 0xe292'2001U, 0xe2a3'3000U,
                     0xe1a0'6f92U, 0xe356'0000U, arm_branch(ne, 5, 0),
                     0xe254'4001U, arm_branch(ne, 7, 0), arm_svc});
  fixture.code32(64, {arm_ldrexd_r2_r3, arm_clrex, arm_svc});
  constexpr std::uint32_t start_low = 0xffff'ff00U;
  fixture.data32(0, start_low);
  fixture.data32(4, 0);
  constexpr unsigned iterations = 20000;
  constexpr std::uint64_t final_value =
      std::uint64_t{start_low} + 2U * iterations;
  std::atomic<bool> go{false};
  std::atomic<unsigned> done{0};
  const auto worker = [&] {
    const auto engine = Fixture::new_engine();
    auto cpu = Fixture::task(false);
    cpu.registers[0] = data_base;
    cpu.registers[4] = iterations;
    while (!go.load())
      std::this_thread::yield();
    for (;;) {
      const auto result = fixture.run_on(*engine, cpu, 1u << 20);
      if (result.reason == ExitReason::system_call)
        break;
      require(result.reason == ExitReason::instruction_budget ||
              result.reason == ExitReason::interrupt);
    }
    ++done;
  };
  std::atomic<std::uint64_t> reads{0};
  /* The reader reads once before it looks at the counters, so a reader the
   * scheduler starts after both counters have finished still checks a read;
   * a read that overlaps the counting is the scheduler's to give. */
  const auto reader = [&] {
    const auto engine = Fixture::new_engine();
    while (!go.load())
      std::this_thread::yield();
    std::uint64_t last = 0;
    do {
      auto cpu = Fixture::task(false, 64);
      cpu.registers[0] = data_base;
      const auto result = fixture.run_on(*engine, cpu, 1u << 20);
      require(result.reason == ExitReason::system_call);
      const std::uint64_t value =
          (cpu.registers[3] << 32U) | cpu.registers[2];
      require(value >= std::max(last, std::uint64_t{start_low}));
      require(value <= final_value);
      last = value;
      ++reads;
    } while (done.load() < 2U);
  };
  BigThread first{worker};
  BigThread second{worker};
  BigThread third{reader};
  go = true;
  first.join();
  second.join();
  third.join();
  require(done == 2 && reads.load() != 0);
  require(fixture.read32(0) == static_cast<std::uint32_t>(final_value));
  require(fixture.read32(4) == static_cast<std::uint32_t>(final_value >> 32));
}

/* The program runs every row, or the rows whose call names contain argv[1]
 * (a mutant is checked against the row it is for). */
int main(int argc, char **argv) {
  const char *const only = argc > 1 ? argv[1] : nullptr;
#define ROW(call)                                                            \
  do {                                                                       \
    if (only == nullptr || std::strstr(#call, only) != nullptr)              \
      call;                                                                  \
  } while (false)
  const uml::testing::RuntimeTestRoute runtime_route;
  require(jit_available() == 1);
  // The two-thread tests run one engine per thread.
  require(uml::cpu::arm64::set_jit_cache_budget(256U * 1024U * 1024U, 5));
  ROW(monitor_rules(0x1a32'0405));
  ROW(atomic_add_loop_fuses_and_counts(0x1a32'0401));
  ROW(conditional_store_compare_and_swap(0x1a32'0402));
  ROW(thumb_fused_add(0x1a32'0403));
  ROW(branch_out_of_the_run(0x1a32'0410));
  ROW(thumb_branch_out_of_the_run(0x1a32'0420));
  ROW(thumb_compare_of_two_low_registers(0x1a32'8000));
  ROW(arm_side_exit_loop_ends(0x1a32'0430));
  ROW(arm_condition_failed_store_loop_ends(0x1a32'0440));
  ROW(thumb_side_exit_loops_end(0x1a32'0450));
  ROW(thumb_it_forms_end(0x1a32'0460));
  ROW(rollback_leaves_the_state_at_the_load(0x1a32'0470, false));
  ROW(rollback_leaves_the_state_at_the_load(0x1a32'0471, true));
  ROW(linked_run_puts_back_what_it_overwrote(0x1a32'0480));
  ROW(a_lost_linked_pass_is_run_again_and_nothing_else());
  ROW(linked_thumb_run_rolls_back_and_follows_a_code_change(0x1a32'04b0));
  ROW(fused_run_without_an_exit_is_a_link_target(0x1a32'0481));
  ROW(byte_and_halfword_runs(0x1a32'0404));
  ROW(faults_and_alignment(0x1a32'0406));
  ROW(two_threads_count_exactly(0x1a32'0407));
  ROW(two_threads_through_kuser_cmpxchg(0x1a32'040a));
  ROW(ordinary_store_beats_the_reservation(0x1a32'0408));
  ROW(stepper_runs_a_state_of_its_own(0x1a32'048f));
  ROW(monitor_ends_as_a_whole(0x1a32'0490));
  ROW(clrex_ends_its_block(0x1a32'0491));
  ROW(clrex_in_an_it_block(0x1a32'0492));
  ROW(flag_setting_middles_fuse(0x1a32'1000));
  ROW(atomic_pair_load_matches_semantic(0x1a32'2000));
  ROW(doubleword_runs_fuse(0x1a32'3000));
  ROW(two_threads_count_a_doubleword(0x1a32'4000));
  ROW(strikes_fail_one_pass_each(0x1a32'5000));
  ROW(tracked_variant_fuses_the_run(0x1a32'0492, false));
  ROW(tracked_variant_fuses_the_run(0x1a32'0493, true));
  ROW(tracked_variant_has_the_blocks_stores(0x1a32'0494));
  ROW(cas_shapes_match_semantic(0x1a32'6000));
  ROW(cas_barrier_stays_outside_the_pair(0x1a32'7000));
  ROW(cas_faults_match_semantic(0x1a32'7100));
  ROW(cas_signal_between_the_load_and_the_store(0x1a32'7200));
  ROW(two_threads_count_by_compare_and_swap(0x1a32'7300));
  ROW(store_free_entry_chains_into_stores(0x1a32'04a0));
  ROW(store_free_entry_under_a_reservation_tracks_the_store(0x1a32'04a1));
  ROW(exclusive_helper_waits_outside_the_publication(0x1a32'04a2));
  ROW(linked_cas_on_a_read_only_page(0x1a32'7400));
  ROW(linked_run_rolls_back_two_registers(0x1a32'7500));
  ROW(linked_run_leaves_by_every_exit(0x1a32'7600));
#undef ROW
  std::puts("arm64-jit-a32-exclusive: ok");
  return 0;
}
