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
#include "arm64_jit_a32_test_support.hpp"
#include "runtime_test_route.hpp"

#include "cpu/arm64/aarch32/semantics_exit_counters.hpp"
#include "cpu/arm64/jit/jit_cache_geometry.hpp"
#include "cpu/arm64/jit/jit_exclusive_run.hpp"
#include "cpu/arm64/jit/jit_executor.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <initializer_list>
#include <optional>
#include <pthread.h>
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


/* ---- The exits of a fused run discard it (rows R10a-R10g) ---------------- */

using ::uml::cpu::EngineEvent;
using Registers = std::initializer_list<std::pair<unsigned, std::uint32_t>>;

struct BlockRun final {
  bool finished{};
  std::size_t retired{};
  std::array<std::uint64_t, 31> registers{};
  std::uint32_t nzcv{};
  std::uint32_t memory{};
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
  require(!::uml::cpu::arm64::jit::testing::compile_a32_linked_block(key, code)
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

/* R10f: a fused block is never a link target. Its rollback publishes nothing,
 * so a predecessor linked into it would lose the registers it changed in the
 * host. Each predecessor stores directly (so its chain holds a publication and
 * a fused block would qualify), sets r4 and r9, and reaches the loop by `b` or
 * by `bx lr`; the loop is compiled first and each runs several passes, so the
 * indirect link is trained and then used. */
void fused_block_is_not_a_link_target(unsigned long generation) {
  Fixture fixture{generation};
  constexpr std::size_t loop_offset = 0x40;
  constexpr std::size_t direct_offset = 0;
  constexpr std::size_t indirect_offset = 0x80;
  constexpr int loop_word = loop_offset / 4;
  fixture.code32(direct_offset,
                 {0xe588'5000U,                 // str r5, [r8]
                  0xe3a0'4064U,                 // mov r4, #100
                  0xe3a0'90c8U,                 // mov r9, #200
                  arm_branch(14, 3, loop_word)}); // b the loop
  fixture.code32(indirect_offset,
                 {0xe588'5000U, 0xe3a0'4064U, 0xe3a0'90c8U,
                  0xe12f'ff1eU});                // bx lr
  fixture.code32(loop_offset,
                 {arm_ldrex_r3, arm_cmp_r3_r1,
                  arm_branch(ne, loop_word + 2, loop_word + 7),
                  arm_strex_r12_r2, arm_cmp_r12_0,
                  arm_branch(ne, loop_word + 5, loop_word), arm_svc,
                  arm_strex_r6_r7, arm_cmp_r6_0,
                  arm_branch(ne, loop_word + 9, loop_word), arm_svc});
  std::vector<std::byte> code(11 * 4);
  fixture.read_code(loop_offset, code);
  require(!::uml::cpu::arm64::jit::testing::compile_a32_linked_block(
               key::a32_key(code_base + loop_offset), code)
               .code.link_target_safe);

  const auto pass = [&](std::size_t offset) {
    auto cpu = start_state(false, offset,
                           {{1, 42}, {2, 42}, {4, 1}, {5, 0x1234}, {6, 9},
                            {7, 43}, {8, data_base + 64}, {9, 2},
                            {14, code_base + loop_offset}});
    fixture.data32(0, 41);
    const auto result = fixture.run(cpu, 4096);
    require(result.reason == ExitReason::system_call);
    require(cpu.registers[4] == 100 && cpu.registers[9] == 200);
    require(cpu.registers[3] == 41 && cpu.registers[6] == 0);
    require(fixture.read32(0) == 43 && fixture.read32(64) == 0x1234);
  };
  // The loop is translated first, entered on its own and taking its store.
  {
    auto cpu = start_state(false, loop_offset, {{1, 41}, {2, 42}, {7, 43}});
    fixture.data32(0, 41);
    require(fixture.run(cpu, 4096).reason == ExitReason::system_call);
  }
  for (unsigned round = 0; round < 4U; ++round) {
    pass(direct_offset);
    pass(indirect_offset);
  }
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

/* One block of an executor over `fixture`'s address space. */
struct Stepper final {
  Stepper(Fixture &fixture, std::uint64_t pc)
      : generation{fixture.generation()} {
    require(executor.begin_execution(generation, pc));
  }
  ~Stepper() { executor.end_execution(); }
  EngineEvent block(arm64::CpuState &cpu) {
    executed = 0;
    return executor.run_a32_block(cpu, memory, generation, executed);
  }
  ::uml::cpu::arm64::JitExecutor executor;
  ::uml::memory::StaticGuestMemory memory;
  unsigned long generation;
  std::size_t executed{};
};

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
    require(stepper.block(cpu) == EngineEvent::continued);
    require(stepper.executed == 5U);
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
  [[nodiscard]] bool same_state(const Outcome &other) const {
    return registers == other.registers && pc == other.pc &&
           nzcv == other.nzcv && memory == other.memory &&
           memory_high == other.memory_high &&
           exclusive_size == other.exclusive_size &&
           exclusive_key == other.exclusive_key && retired == other.retired &&
           event == other.event &&
           (finished || (fault_address == other.fault_address &&
                         fault_alignment == other.fault_alignment));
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
                                  Interference *interference = nullptr) {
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
  }
  outcome.registers = cpu.registers;
  outcome.pc = cpu.pc;
  outcome.nzcv = cpu.nzcv;
  outcome.exclusive_size = cpu.exclusive_size;
  outcome.exclusive_key = cpu.exclusive_key;
  outcome.memory = fixture.read32(offset);
  outcome.memory_high = fixture.read32(offset + 4U);
  return outcome;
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
      std::vector<std::byte> bytes(shape.thumb ? shape.halves.size() * 2U
                                               : shape.arm.size() * 4U);
      fixture.read_code(0, bytes);
      const auto key = shape.thumb ? key::t32_key(code_base)
                                   : key::a32_key(code_base);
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
      auto cpu = Fixture::task(shape.thumb);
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
    auto first = Fixture::task(shape.thumb);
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
    auto first = Fixture::task(shape.thumb);
    Stepper native{fixture, first.pc};
    Stepper control{fixture, first.pc};
    control.executor.set_single_step(true);
    Stepper writer{fixture, Fixture::task(false, Interference::writer_offset).pc};
    std::size_t index = 0;
    for (const auto &state : trials) {
      const std::size_t offset = index++ * guest_page;
      const auto start = [&] {
        auto cpu = Fixture::task(shape.thumb);
        cpu.registers[0] = data_base + static_cast<std::uint32_t>(offset);
        cpu.registers[1] = state.r1;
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

int main() {
  const uml::testing::RuntimeTestRoute runtime_route;
  require(jit_available() == 1);
  // The two-thread tests run one engine per thread.
  require(uml::cpu::arm64::set_jit_cache_budget(256U * 1024U * 1024U, 5));
  monitor_rules(0x1a32'0405);
  atomic_add_loop_fuses_and_counts(0x1a32'0401);
  conditional_store_compare_and_swap(0x1a32'0402);
  thumb_fused_add(0x1a32'0403);
  branch_out_of_the_run(0x1a32'0410);
  thumb_branch_out_of_the_run(0x1a32'0420);
  arm_side_exit_loop_ends(0x1a32'0430);
  arm_condition_failed_store_loop_ends(0x1a32'0440);
  thumb_side_exit_loops_end(0x1a32'0450);
  thumb_it_forms_end(0x1a32'0460);
  rollback_leaves_the_state_at_the_load(0x1a32'0470, false);
  rollback_leaves_the_state_at_the_load(0x1a32'0471, true);
  fused_block_is_not_a_link_target(0x1a32'0480);
  byte_and_halfword_runs(0x1a32'0404);
  faults_and_alignment(0x1a32'0406);
  two_threads_count_exactly(0x1a32'0407);
  two_threads_through_kuser_cmpxchg(0x1a32'040a);
  ordinary_store_beats_the_reservation(0x1a32'0408);
  monitor_ends_as_a_whole(0x1a32'0490);
  clrex_ends_its_block(0x1a32'0491);
  clrex_in_an_it_block(0x1a32'0492);
  flag_setting_middles_fuse(0x1a32'1000);
  atomic_pair_load_matches_semantic(0x1a32'2000);
  doubleword_runs_fuse(0x1a32'3000);
  two_threads_count_a_doubleword(0x1a32'4000);
  strikes_fail_one_pass_each(0x1a32'5000);
  tracked_variant_fuses_the_run(0x1a32'0492, false);
  tracked_variant_fuses_the_run(0x1a32'0493, true);
  tracked_variant_has_the_blocks_stores(0x1a32'0494);
  std::puts("arm64-jit-a32-exclusive: ok");
  return 0;
}
