// SPDX-License-Identifier: GPL-2.0-or-later
/* The exits that the cold paths of one AArch32 translation share: the call of
 * the slow helper, the refill of the TLB (which leaves the host flags alone),
 * a fault, the write-back of the registers a translation keeps in the host,
 * and the frame that every exit leaves through. Each row runs the same
 * program from two different blocks, in A32 and in T32, through every one of
 * its sites, and checks the guest state exactly: the instructions retired,
 * the fault and its address and access, every register, and the program
 * counter the exit left. The rows hold whichever way the paths are laid out. */
#include "arm64_jit_a32_test_support.hpp"
#include "runtime_test_route.hpp"

#include "cpu/arm64/aarch32/semantics_exit_counters.hpp"
#include "cpu/arm64/jit/jit_compile_arena.hpp"
#include "cpu/arm64/jit/jit_emitter.hpp"
#include "memory/tlb.hpp"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

using namespace uml::emulator::tests;
using namespace uml::emulator::tests::a32;
using ::uml::cpu::ExitReason;

namespace {

namespace aarch32 = ::uml::cpu::arm64::aarch32;

enum class Isa { a32, t32 };
constexpr Isa both[] = {Isa::a32, Isa::t32};

/* Outside every mapping the fixture makes. */
constexpr std::uint32_t unmapped = 0x6000'0000U;
/* A read-only page: the first code page again. */
constexpr std::uint32_t read_only = 0x5200'0000U;

[[nodiscard]] const char *name(Isa isa) { return isa == Isa::a32 ? "A32" : "T32"; }
[[nodiscard]] std::size_t unit(Isa isa) { return isa == Isa::a32 ? 4U : 2U; }

[[noreturn]] void fail(Isa isa, std::size_t offset, const char *row,
                       const std::string &what) {
  std::fprintf(stderr, "%s (%s at +%zx): %s\n", row, name(isa), offset,
               what.c_str());
  std::abort();
}

/* One instruction of the rows' programs in either instruction set. The
 * loads, stores and arithmetic use r0-r7, which both encodings reach. */
struct Insn final {
  enum Kind {
    mov, mov_reg, mov_eq, mov_ne, add, ldr, str, ldr_wb, str_wb, svc, branch,
    beq, bx_lr, udf, it_eq_t_t_e, cmp, ldm3
  } kind;
  unsigned rd{}, rn{};
  std::uint32_t imm{};
  /* A branch's target, as a code offset. */
  std::size_t target{};
};

[[nodiscard]] Insn mov(unsigned rd, std::uint32_t imm) {
  return {Insn::mov, rd, 0, imm};
}
/* MOV rd, rm: any registers. */
[[nodiscard]] Insn mov_reg(unsigned rd, unsigned rm) {
  return {Insn::mov_reg, rd, rm};
}
/* MOVEQ and MOVNE rd, #imm: in T32, an IT block of one and the move. */
[[nodiscard]] Insn mov_eq(unsigned rd, std::uint32_t imm) {
  return {Insn::mov_eq, rd, 0, imm};
}
[[nodiscard]] Insn mov_ne(unsigned rd, std::uint32_t imm) {
  return {Insn::mov_ne, rd, 0, imm};
}
[[nodiscard]] Insn add(unsigned rd, unsigned rn, std::uint32_t imm) {
  return {Insn::add, rd, rn, imm};
}
[[nodiscard]] Insn ldr(unsigned rt, unsigned rn, std::uint32_t imm = 0) {
  return {Insn::ldr, rt, rn, imm};
}
[[nodiscard]] Insn str(unsigned rt, unsigned rn, std::uint32_t imm = 0) {
  return {Insn::str, rt, rn, imm};
}
/* Pre-indexed with write-back, which only A32 has in this subset. */
[[nodiscard]] Insn ldr_wb(unsigned rt, unsigned rn, std::uint32_t imm) {
  return {Insn::ldr_wb, rt, rn, imm};
}
[[nodiscard]] Insn str_wb(unsigned rt, unsigned rn, std::uint32_t imm) {
  return {Insn::str_wb, rt, rn, imm};
}
/* LDM rn, {rt, r8, r9}: twelve bytes, which the slow helper reads where
 * they cross a page. */
[[nodiscard]] Insn ldm3(unsigned rt, unsigned rn) { return {Insn::ldm3, rt, rn}; }
[[nodiscard]] Insn svc() { return {Insn::svc}; }
[[nodiscard]] Insn branch_to(std::size_t target) {
  return {Insn::branch, 0, 0, 0, target};
}
[[nodiscard]] Insn beq(std::size_t target) {
  return {Insn::beq, 0, 0, 0, target};
}
[[nodiscard]] Insn bx_lr() { return {Insn::bx_lr}; }
/* CMP rn, rm. */
[[nodiscard]] Insn cmp(unsigned rn, unsigned rm) { return {Insn::cmp, rm, rn}; }
[[nodiscard]] Insn udf() { return {Insn::udf}; }
/* T32 only: the IT block ITTE EQ. */
[[nodiscard]] Insn itte_eq() { return {Insn::it_eq_t_t_e}; }

/* Writes the program at `offset`. */
void place(Fixture &fixture, Isa isa, std::size_t offset,
           const std::vector<Insn> &program) {
  std::size_t at = offset;
  for (const auto &i : program) {
    if (isa == Isa::a32) {
      std::uint32_t w = 0;
      switch (i.kind) {
      case Insn::mov: w = 0xe3a0'0000U | i.rd << 12 | i.imm; break;
      case Insn::mov_reg: w = 0xe1a0'0000U | i.rd << 12 | i.rn; break;
      case Insn::mov_eq: w = 0x03a0'0000U | i.rd << 12 | i.imm; break;
      case Insn::mov_ne: w = 0x13a0'0000U | i.rd << 12 | i.imm; break;
      case Insn::add: w = 0xe280'0000U | i.rn << 16 | i.rd << 12 | i.imm; break;
      case Insn::ldr: w = 0xe590'0000U | i.rn << 16 | i.rd << 12 | i.imm; break;
      case Insn::str: w = 0xe580'0000U | i.rn << 16 | i.rd << 12 | i.imm; break;
      case Insn::ldr_wb: w = 0xe5b0'0000U | i.rn << 16 | i.rd << 12 | i.imm; break;
      case Insn::str_wb: w = 0xe5a0'0000U | i.rn << 16 | i.rd << 12 | i.imm; break;
      case Insn::svc: w = 0xef00'0000U; break;
      case Insn::bx_lr: w = 0xe12f'ff1eU; break;
      case Insn::cmp: w = 0xe150'0000U | i.rn << 16 | i.rd; break;
      case Insn::udf: w = 0xe7f0'00f0U; break;
      case Insn::ldm3: w = 0xe890'0300U | i.rn << 16 | 1U << i.rd; break;
      case Insn::it_eq_t_t_e:
        std::fprintf(stderr, "no A32 IT\n");
        std::abort();
      case Insn::beq:
        w = 0x0a00'0000U |
            (static_cast<std::uint32_t>((static_cast<std::ptrdiff_t>(i.target) -
                                         static_cast<std::ptrdiff_t>(at) - 8) /
                                        4) &
             0x00ff'ffffU);
        break;
      case Insn::branch:
        w = 0xea00'0000U |
            (static_cast<std::uint32_t>((static_cast<std::ptrdiff_t>(i.target) -
                                         static_cast<std::ptrdiff_t>(at) - 8) /
                                        4) &
             0x00ff'ffffU);
        break;
      }
      fixture.code32(at, {w});
    } else {
      std::uint16_t h = 0;
      switch (i.kind) {
      case Insn::mov: h = static_cast<std::uint16_t>(0x2000U | i.rd << 8 | i.imm); break;
      case Insn::mov_reg:
        h = static_cast<std::uint16_t>(0x4600U | (i.rd >> 3) << 7 | i.rn << 3 |
                                       (i.rd & 7U));
        break;
      case Insn::mov_eq:
      case Insn::mov_ne:
        fixture.code16(at, {static_cast<std::uint16_t>(
                               i.kind == Insn::mov_eq ? 0xbf08U : 0xbf18U)});
        at += 2;
        h = static_cast<std::uint16_t>(0x2000U | i.rd << 8 | i.imm);
        break;
      case Insn::add: h = static_cast<std::uint16_t>(0x1c00U | i.imm << 6 | i.rn << 3 | i.rd); break;
      case Insn::ldr: h = static_cast<std::uint16_t>(0x6800U | (i.imm / 4U) << 6 | i.rn << 3 | i.rd); break;
      case Insn::str: h = static_cast<std::uint16_t>(0x6000U | (i.imm / 4U) << 6 | i.rn << 3 | i.rd); break;
      case Insn::svc: h = 0xdf00U; break;
      case Insn::bx_lr: h = 0x4770U; break;
      case Insn::cmp: h = static_cast<std::uint16_t>(0x4280U | i.rd << 3 | i.rn); break;
      case Insn::udf: h = 0xde00U; break;
      case Insn::ldm3:
        fixture.code16(at, {static_cast<std::uint16_t>(0xe890U | i.rn)});
        at += 2;
        h = static_cast<std::uint16_t>(0x0300U | 1U << i.rd);
        break;
      case Insn::it_eq_t_t_e: h = 0xbf06U; break;
      case Insn::beq:
        h = static_cast<std::uint16_t>(
            0xd000U |
            (static_cast<std::uint32_t>((static_cast<std::ptrdiff_t>(i.target) -
                                         static_cast<std::ptrdiff_t>(at) - 4) /
                                        2) &
             0xffU));
        break;
      case Insn::branch:
        h = static_cast<std::uint16_t>(
            0xe000U |
            (static_cast<std::uint32_t>((static_cast<std::ptrdiff_t>(i.target) -
                                         static_cast<std::ptrdiff_t>(at) - 4) /
                                        2) &
             0x7ffU));
        break;
      case Insn::ldr_wb:
      case Insn::str_wb:
        std::fprintf(stderr, "no T16 form\n");
        std::abort();
      }
      fixture.code16(at, {h});
    }
    at += unit(isa);
  }
}

/* The instructions a program retires when it runs to its end: T32's
 * conditional moves are two (the IT instruction and the move). */
[[nodiscard]] std::size_t retired_of(Isa isa, const std::vector<Insn> &program) {
  std::size_t retired = program.size();
  if (isa == Isa::t32)
    for (const auto &i : program)
      retired += i.kind == Insn::mov_eq || i.kind == Insn::mov_ne ? 1U : 0U;
  return retired;
}

struct Regs final {
  std::array<std::uint32_t, 15> r{};
};

/* The initial registers: every one distinct and recognizable. */
[[nodiscard]] Regs initial() {
  Regs regs;
  for (unsigned i = 0; i < 15; ++i)
    regs.r[i] = 0xdead'0000U | i << 4 | i;
  regs.r[13] = data_base + static_cast<std::uint32_t>(guest_page);
  return regs;
}

/* Data bytes of a recognizable pattern from `first`. */
[[nodiscard]] std::uint8_t pattern(std::size_t index) {
  return static_cast<std::uint8_t>(index * 7U + 3U);
}
[[nodiscard]] std::uint32_t data_word(std::size_t offset) {
  std::uint32_t value = 0;
  for (unsigned i = 0; i < 4; ++i)
    value |= std::uint32_t{pattern(offset + i)} << (8 * i);
  return value;
}
void fill_data(Fixture &fixture, std::size_t pages) {
  std::vector<std::byte> bytes(pages * guest_page);
  for (std::size_t i = 0; i < bytes.size(); ++i)
    bytes[i] = std::byte{pattern(i)};
  fixture.data_bytes(0, bytes);
}

constexpr std::size_t unchecked = ~std::size_t{0};

struct Expected final {
  ExitReason reason{ExitReason::system_call};
  std::size_t retired{unchecked};
  /* A fault's address, and whether its access is a write. */
  std::uint32_t fault_address{};
  bool fault_write{};
  Regs regs;
  /* The code offset the program counter names after the exit: for a fault,
   * the first instruction that did not retire. */
  std::size_t pc_offset{unchecked};
  /* The flags at the start. */
  std::uint32_t nzcv{};
  /* The flags at the end, when `flags_at_end` says to check them. */
  bool flags_at_end{};
  std::uint32_t nzcv_end{};
};

/* The flags that CMP a, b leaves. */
[[nodiscard]] std::uint32_t flags_of_compare(std::uint32_t a, std::uint32_t b) {
  const std::uint32_t d = a - b;
  return (d >> 31 << 31) | (a == b ? flag_z : 0U) | (a >= b ? flag_c : 0U) |
         (((a ^ b) & (a ^ d)) >> 31 << 28);
}

void check(Fixture &fixture, Isa isa, std::size_t offset, const char *row,
           const Regs &start, const Expected &e, std::size_t budget = 4096) {
  auto cpu = Fixture::task(isa == Isa::t32, offset);
  for (unsigned i = 0; i < 15; ++i)
    cpu.registers[i] = start.r[i];
  cpu.nzcv = e.nzcv;
  const auto result = fixture.run(cpu, budget);
  char text[200];
  const auto bad = [&](const char *what) {
    std::snprintf(text, sizeof text,
                  "%s (reason %d retired %llu, expected %d / %llu)", what,
                  static_cast<int>(result.reason),
                  static_cast<unsigned long long>(result.retired_instructions),
                  static_cast<int>(e.reason),
                  static_cast<unsigned long long>(e.retired));
    fail(isa, offset, row, text);
  };
  if (result.reason != e.reason)
    bad("exit reason");
  if (e.retired != unchecked && result.retired_instructions != e.retired)
    bad("retired instructions");
  if (e.reason == ExitReason::memory_fault) {
    if (result.fault.address != e.fault_address) {
      std::snprintf(text, sizeof text, "fault address %llx, expected %x",
                    static_cast<unsigned long long>(result.fault.address),
                    e.fault_address);
      fail(isa, offset, row, text);
    }
    if ((result.fault.access == ::uml::memory::MemoryAccess::write) != e.fault_write)
      bad("fault access");
    if (result.fault.alignment)
      bad("fault alignment");
  }
  if (e.flags_at_end && cpu.nzcv != e.nzcv_end) {
    std::snprintf(text, sizeof text, "flags %08x, expected %08x",
                  static_cast<unsigned>(cpu.nzcv), e.nzcv_end);
    fail(isa, offset, row, text);
  }
  if (e.pc_offset != unchecked) {
    const auto at = code_base + static_cast<std::uint32_t>(e.pc_offset);
    if (cpu.pc != (isa == Isa::t32 ? aarch32::t32_key(at) : aarch32::a32_key(at)))
      bad("program counter");
  }
  for (unsigned i = 0; i < 15; ++i) {
    if (static_cast<std::uint32_t>(cpu.registers[i]) != e.regs.r[i] ||
        (cpu.registers[i] >> 32) != 0) {
      std::snprintf(text, sizeof text, "r%u is %08x, expected %08x", i,
                    static_cast<std::uint32_t>(cpu.registers[i]), e.regs.r[i]);
      fail(isa, offset, row, text);
    }
  }
}

/* A fault in each of the two accesses of a block, and no fault: the
 * instructions before the fault have changed their registers, the faulting
 * one and the ones after it have changed nothing, and the key is the
 * faulting instruction's. */
void fault_state(unsigned long generation) {
  Fixture fixture{generation, 2, 2};
  fill_data(fixture, 2);
  const std::vector<Insn> program = {
      mov(4, 5), add(5, 4, 1), ldr(6, 1), ldr(7, 2), str(4, 3), mov(0, 9), svc()};
  for (const auto isa : both) {
    for (const std::size_t offset : {std::size_t{0}, std::size_t{0x100}}) {
      place(fixture, isa, offset, program);
      const std::size_t u = unit(isa);
      // The second load faults.
      Regs start = initial();
      start.r[1] = data_base;
      start.r[2] = unmapped;
      start.r[3] = data_base + 16;
      Expected e;
      e.reason = ExitReason::memory_fault;
      e.retired = 3;
      e.fault_address = unmapped;
      e.pc_offset = offset + 3 * u;
      e.regs = start;
      e.regs.r[4] = 5;
      e.regs.r[5] = 6;
      e.regs.r[6] = data_word(0);
      check(fixture, isa, offset, "fault_state: the load", start, e);
      // The store faults, after the load that comes first has completed.
      start.r[2] = data_base + 8;
      start.r[3] = unmapped;
      e = {};
      e.reason = ExitReason::memory_fault;
      e.retired = 4;
      e.fault_address = unmapped;
      e.fault_write = true;
      e.pc_offset = offset + 4 * u;
      e.regs = start;
      e.regs.r[4] = 5;
      e.regs.r[5] = 6;
      e.regs.r[6] = data_word(0);
      e.regs.r[7] = data_word(8);
      check(fixture, isa, offset, "fault_state: the store", start, e);
      // Neither faults.
      start.r[3] = data_base + 16;
      e = {};
      e.reason = ExitReason::system_call;
      e.retired = 7;
      e.regs = start;
      e.regs.r[4] = 5;
      e.regs.r[5] = 6;
      e.regs.r[6] = data_word(0);
      e.regs.r[7] = data_word(8);
      e.regs.r[0] = 9;
      check(fixture, isa, offset, "fault_state: no fault", start, e);
      if (fixture.read32(16) != 5U)
        fail(isa, offset, "fault_state", "the store did not reach memory");
    }
  }
}

/* An LDM of three registers that crosses a page runs in the slow helper,
 * which retires it and ends the block: each of the three in turn is the one
 * that does, and the block goes on in the next. */
void slow_helper_sites(unsigned long generation) {
  Fixture fixture{generation, 2, 2};
  fill_data(fixture, 2);
  aarch32::reset_a32_library_exits();
  aarch32::count_a32_library_exits(true);
  const std::vector<Insn> program = {mov(0, 1),  ldm3(4, 1),   ldm3(5, 2),
                                     ldm3(6, 3), add(7, 6, 1), svc()};
  const std::uint32_t crossing = data_base + static_cast<std::uint32_t>(guest_page) - 4U;
  const std::size_t crossing_offset = guest_page - 4U;
  for (const auto isa : both) {
    for (const std::size_t offset : {std::size_t{0}, std::size_t{0x100}}) {
      place(fixture, isa, offset, program);
      for (unsigned site = 0; site < 3; ++site) {
        Regs start = initial();
        std::array<std::uint32_t, 3> at = {data_base + 32U, data_base + 40U,
                                           data_base + 48U};
        std::array<std::size_t, 3> from = {32U, 40U, 48U};
        at[site] = crossing;
        from[site] = crossing_offset;
        start.r[1] = at[0];
        start.r[2] = at[1];
        start.r[3] = at[2];
        Expected e;
        e.retired = program.size();
        e.regs = start;
        e.regs.r[0] = 1;
        e.regs.r[4] = data_word(from[0]);
        e.regs.r[5] = data_word(from[1]);
        e.regs.r[6] = data_word(from[2]);
        e.regs.r[7] = data_word(from[2]) + 1U;
        e.regs.r[8] = data_word(from[2] + 4U);
        e.regs.r[9] = data_word(from[2] + 8U);
        const auto before = aarch32::a32_library_exit_total();
        check(fixture, isa, offset, "slow_helper_sites", start, e);
        if (aarch32::a32_library_exit_total() - before != 1U)
          fail(isa, offset, "slow_helper_sites",
               "the crossing load did not make exactly one library exit");
      }
    }
  }
  aarch32::count_a32_library_exits(false);
}

/* Four accesses to four pages, all of which refill the TLB: two reads and two
 * writes, the immediate forms and, in A32, the pre-indexed ones. Each ISA and
 * offset has a fixture of its own, so that its first pass finds the TLB cold
 * and runs every refill; the second finds it warm.
 * Mutant: the refill's address is off by four. */
void refill_sites(unsigned long generation) {
  unsigned long id = generation;
  for (const auto isa : both) {
    std::vector<Insn> program = {ldr(4, 1, 4), ldr(5, 2), str(4, 3), str(5, 6, 8)};
    if (isa == Isa::a32) {
      program.push_back(ldr_wb(7, 2, 8));
      program.push_back(str_wb(4, 3, 12));
    }
    program.push_back(svc());
    for (const std::size_t offset : {std::size_t{0}, std::size_t{0x100}}) {
      Fixture fixture{id += 0x1000, 2, 4};
      fill_data(fixture, 4);
      place(fixture, isa, offset, program);
      Regs start = initial();
      start.r[1] = data_base;
      start.r[2] = data_base + static_cast<std::uint32_t>(guest_page) + 16U;
      start.r[3] = data_base + 2U * static_cast<std::uint32_t>(guest_page);
      start.r[6] = data_base + 3U * static_cast<std::uint32_t>(guest_page);
      for (unsigned pass = 0; pass < 2; ++pass) {
        Expected e;
        e.retired = program.size();
        e.regs = start;
        e.regs.r[4] = data_word(4);
        e.regs.r[5] = data_word(guest_page + 16);
        if (isa == Isa::a32) {
          e.regs.r[7] = data_word(guest_page + 24);
          e.regs.r[2] = start.r[2] + 8U;
          e.regs.r[3] = start.r[3] + 12U;
        }
        check(fixture, isa, offset, "refill_sites", start, e);
        if (fixture.read32(2 * guest_page) != data_word(4))
          fail(isa, offset, "refill_sites", "the store to the third page is wrong");
        if (fixture.read32(3 * guest_page + 8) != data_word(guest_page + 16))
          fail(isa, offset, "refill_sites", "the store to the fourth page is wrong");
        if (isa == Isa::a32 && fixture.read32(2 * guest_page + 12) != data_word(4))
          fail(isa, offset, "refill_sites", "the pre-indexed store is wrong");
      }
    }
  }
}

/* A page that is readable and not writable refills for a read and refuses a
 * refill for a write. */
void read_only_page(unsigned long generation) {
  Fixture fixture{generation, 2, 2};
  fixture.map_code_alias(read_only);
  for (const auto isa : both) {
    for (const std::size_t offset : {std::size_t{0}, std::size_t{0x100}}) {
      const std::vector<Insn> program = {ldr(4, 1), str(5, 1), mov(0, 9), svc()};
      place(fixture, isa, offset, program);
      Regs start = initial();
      start.r[1] = read_only + static_cast<std::uint32_t>(offset);
      std::array<std::byte, 4> word{};
      fixture.read_code(offset, word);
      std::uint32_t first = 0;
      std::memcpy(&first, word.data(), 4);
      Expected e;
      e.reason = ExitReason::memory_fault;
      e.retired = 1;
      e.fault_address = start.r[1];
      e.fault_write = true;
      e.pc_offset = offset + unit(isa);
      e.regs = start;
      e.regs.r[4] = first;
      check(fixture, isa, offset, "read_only_page", start, e);
    }
  }
}

/* A store never takes the displaced read translation. The page is readable
 * and not writable, and the read of a page a table apart has moved its read
 * translation beside the table when the store misses. */
void displaced_read_does_not_serve_a_store(unsigned long generation) {
  constexpr std::uint32_t alias =
      read_only + static_cast<std::uint32_t>(::uml::memory::tlb_entry_count * guest_page);
  Fixture fixture{generation, 2, 2};
  fill_data(fixture, 2);
  fixture.map_code_alias(read_only);
  fixture.map_data_alias(alias, 0);
  for (const auto isa : both) {
    for (const std::size_t offset : {std::size_t{0}, std::size_t{0x100}}) {
      const std::vector<Insn> program = {ldr(4, 1), ldr(6, 2), str(5, 1), svc()};
      place(fixture, isa, offset, program);
      Regs start = initial();
      start.r[1] = read_only + static_cast<std::uint32_t>(offset);
      start.r[2] = alias + 8U;
      std::array<std::byte, 4> before{}, after{};
      fixture.read_code(offset, before);
      Expected e;
      e.reason = ExitReason::memory_fault;
      e.retired = 2;
      e.fault_address = start.r[1];
      e.fault_write = true;
      e.pc_offset = offset + 2U * unit(isa);
      e.regs = start;
      std::memcpy(&e.regs.r[4], before.data(), 4);
      e.regs.r[6] = data_word(8);
      for (unsigned pass = 0; pass < 2; ++pass)
        check(fixture, isa, offset, "displaced_read_does_not_serve_a_store",
              start, e);
      fixture.read_code(offset, after);
      if (before != after)
        fail(isa, offset, "displaced_read_does_not_serve_a_store",
             "the store reached the page");
    }
  }
}

/* A load whose read translation the load of a page a table apart has moved
 * beside the table is served from there, at the address it names. The pages
 * are the fixture's two, the second mapped one table above the first.
 * Mutant: the served load takes the delta for its address. */
void displaced_read_serves_a_load(unsigned long generation) {
  constexpr std::uint32_t alias =
      data_base + static_cast<std::uint32_t>(::uml::memory::tlb_entry_count * guest_page);
  Fixture fixture{generation, 2, 2};
  fill_data(fixture, 2);
  fixture.map_data_alias(alias, 1);
  const std::vector<Insn> program = {ldr(3, 1),    ldr(4, 2),    ldr(5, 1, 4),
                                     ldr(6, 2, 4), ldr(7, 1, 8), svc()};
  for (const auto isa : both) {
    for (const std::size_t offset : {std::size_t{0}, std::size_t{0x100}}) {
      place(fixture, isa, offset, program);
      Regs start = initial();
      start.r[1] = data_base + 32U;
      start.r[2] = alias + 40U;
      Expected e;
      e.retired = program.size();
      e.regs = start;
      e.regs.r[3] = data_word(32);
      e.regs.r[4] = data_word(guest_page + 40);
      e.regs.r[5] = data_word(36);
      e.regs.r[6] = data_word(guest_page + 44);
      e.regs.r[7] = data_word(40);
      for (unsigned pass = 0; pass < 2; ++pass)
        check(fixture, isa, offset, "displaced_read_serves_a_load", start, e);
    }
  }
}

/* A program that gives every register a value of its own: r0-r7 directly, and
 * r8-r14 through r0, which it then sets back. */
[[nodiscard]] std::vector<Insn> every_register_prelude() {
  std::vector<Insn> prelude;
  for (unsigned i = 0; i < 8; ++i)
    prelude.push_back(mov(i, 0x40U + i));
  for (unsigned i = 8; i < 15; ++i) {
    prelude.push_back(mov(0, 0x50U + i));
    prelude.push_back(mov_reg(i, 0));
  }
  prelude.push_back(mov(0, 0x40U));
  return prelude;
}

[[nodiscard]] Regs after_every_register_prelude(Regs start) {
  for (unsigned i = 0; i < 8; ++i)
    start.r[i] = 0x40U + i;
  for (unsigned i = 8; i < 15; ++i)
    start.r[i] = 0x50U + i;
  return start;
}

/* Registers that a chain of linked blocks keeps in the host are written back
 * whole when the second block faults: the ones the first block changed, the
 * ones the second did, and the ones that nothing touched. The second and third
 * runs follow the link. */
void write_back_after_a_link(unsigned long generation) {
  Fixture fixture{generation, 2, 2};
  fill_data(fixture, 2);
  for (const auto isa : both) {
    const std::size_t second = 0x100;
    auto first_block = every_register_prelude();
    first_block.push_back(branch_to(second));
    const std::vector<Insn> second_block = {mov(1, 7), ldr(6, 2), svc()};
    place(fixture, isa, 0, first_block);
    place(fixture, isa, second, second_block);
    Regs start = initial();
    // The first block sets r2 to 0x42, an address nothing maps.
    Expected e;
    e.reason = ExitReason::memory_fault;
    e.fault_address = 0x42U;
    e.retired = retired_of(isa, first_block) + 1U;
    e.pc_offset = second + unit(isa);
    e.regs = after_every_register_prelude(start);
    e.regs.r[1] = 7;
    for (unsigned run = 0; run < 3; ++run)
      check(fixture, isa, 0, "write_back_after_a_link", start, e);
  }
}

/* The same register state at every kind of exit: a block that gives the
 * registers values ends in a supervisor call, an undefined instruction, an
 * indirect branch, a taken and a not-taken conditional branch, or runs on
 * into a loop that the budget stops. The kept registers are all written back
 * at each, the ones the block did not touch included. With `high` the block
 * gives r8-r14 values too, and no exit is an indirect branch (the link
 * register would be its target). */
void every_exit_writes_back(unsigned long generation, bool high) {
  Fixture fixture{generation, 2, 2};
  for (const auto isa : both) {
    const unsigned count = isa == Isa::a32 ? 13U : 8U;
    const std::size_t u = unit(isa);
    const std::size_t target = 0x100;
    std::vector<Insn> prelude;
    if (high) {
      prelude = every_register_prelude();
    } else {
      for (unsigned i = 0; i < count; ++i)
        prelude.push_back(mov(i, 0x40U + i));
    }
    const std::size_t prelude_units = retired_of(isa, prelude);
    struct Exit final {
      const char *name;
      std::vector<Insn> tail;
      ExitReason reason;
      /* The retired instructions after the prelude, and the program counter
       * as an offset from the end of the prelude (from the target block's
       * start when `in_target`). */
      std::size_t retired_after;
      bool in_target;
      std::size_t pc_after;
    };
    std::vector<Exit> exits = {
        {"svc", {svc()}, ExitReason::system_call, 1, false, u},
        {"undefined", {udf()}, ExitReason::illegal_instruction, 0, false, 0},
        {"beq taken", {cmp(0, 0), beq(target), svc()}, ExitReason::system_call,
         3, true, u},
        {"beq not taken", {cmp(0, 1), beq(target), svc()},
         ExitReason::system_call, 3, false, 3 * u},
    };
    if (!high)
      exits.push_back({"bx lr", {bx_lr()}, ExitReason::system_call, 2, true, u});
    for (const auto &exit : exits) {
      std::vector<Insn> block = prelude;
      block.insert(block.end(), exit.tail.begin(), exit.tail.end());
      place(fixture, isa, 0, block);
      place(fixture, isa, target, {svc()});
      Regs start = initial();
      start.r[14] = code_base + static_cast<std::uint32_t>(target) +
                    (isa == Isa::t32 ? 1U : 0U);
      Expected e;
      e.reason = exit.reason;
      e.retired = prelude_units + exit.retired_after;
      e.pc_offset = exit.in_target ? target + exit.pc_after
                                   : (block.size() - exit.tail.size()) * u +
                                         exit.pc_after;
      if (high) {
        e.regs = after_every_register_prelude(start);
      } else {
        e.regs = start;
        for (unsigned i = 0; i < count; ++i)
          e.regs.r[i] = 0x40U + i;
      }
      for (unsigned run = 0; run < 3; ++run)
        check(fixture, isa, 0, exit.name, start, e);
    }
    // A block that jumps to a loop: the budget stops it in the loop's block,
    // and the registers go back to the task.
    auto block = prelude;
    block.push_back(branch_to(target));
    place(fixture, isa, 0, block);
    place(fixture, isa, target, {branch_to(target)});
    Regs start = initial();
    Expected e;
    e.reason = ExitReason::instruction_budget;
    e.pc_offset = target;
    if (high) {
      e.regs = after_every_register_prelude(start);
    } else {
      e.regs = start;
      for (unsigned i = 0; i < count; ++i)
        e.regs.r[i] = 0x40U + i;
    }
    for (unsigned run = 0; run < 3; ++run)
      check(fixture, isa, 0, "budget", start, e, 50);
  }
}

/* The flags that a guest instruction set stay in the host across the refill of
 * the TLB, the read's and the write's: the conditional moves after the access
 * see them and the flags at the end are the compare's, whichever of the four
 * are set. Each case has a fixture of its own, so that the TLB is cold and
 * both refills run, in A32 and in T32.
 * Mutants: a refill tail clears the flags, or sets Z. */
void refill_keeps_the_flags(unsigned long generation) {
  const std::vector<Insn> program = {
      cmp(0, 1), ldr(4, 2), str(6, 3), mov_eq(5, 1), mov_ne(7, 2), svc()};
  // Equal; below (N); above with a signed overflow (C, V); below with one
  // (N, V); and above, with nothing but C.
  const std::pair<std::uint32_t, std::uint32_t> operands[] = {
      {5U, 5U}, {5U, 6U}, {0x8000'0000U, 1U}, {0x7fff'ffffU, 0xffff'ffffU},
      {1U, 0U}};
  unsigned long id = generation;
  for (const auto isa : both) {
    for (const std::size_t offset : {std::size_t{0}, std::size_t{0x100}}) {
      for (const auto &[left, right] : operands) {
        Fixture fixture{id += 0x1000, 2, 4};
        fill_data(fixture, 4);
        place(fixture, isa, offset, program);
        Regs start = initial();
        start.r[0] = left;
        start.r[1] = right;
        start.r[2] = data_base + static_cast<std::uint32_t>(guest_page) + 8U;
        start.r[3] = data_base + 3U * static_cast<std::uint32_t>(guest_page);
        Expected e;
        e.retired = retired_of(isa, program);
        e.regs = start;
        e.regs.r[4] = data_word(guest_page + 8);
        if (left == right)
          e.regs.r[5] = 1;
        else
          e.regs.r[7] = 2;
        e.flags_at_end = true;
        e.nzcv_end = flags_of_compare(left, right);
        check(fixture, isa, offset, "refill_keeps_the_flags", start, e);
      }
    }
  }
}

/* The slow helper inside a T32 IT block: the instruction that goes through it
 * is conditional, and the block resumes with the rest of the IT state. A load
 * whose condition fails never reaches the helper, whatever its address. */
void slow_helper_in_an_it_block(unsigned long generation) {
  Fixture fixture{generation, 2, 2};
  fill_data(fixture, 2);
  aarch32::reset_a32_library_exits();
  aarch32::count_a32_library_exits(true);
  const std::vector<Insn> program = {itte_eq(),  ldm3(4, 1),   ldm3(5, 2),
                                     ldm3(6, 3), add(7, 5, 1), svc()};
  const std::uint32_t crossing =
      data_base + static_cast<std::uint32_t>(guest_page) - 4U;
  const std::size_t crossing_offset = guest_page - 4U;
  for (const std::size_t offset : {std::size_t{0}, std::size_t{0x100}}) {
    place(fixture, Isa::t32, offset, program);
    for (const std::uint32_t flags : {flag_z, std::uint32_t{0}}) {
      for (unsigned site = 0; site < 3; ++site) {
        Regs start = initial();
        std::array<std::uint32_t, 3> at = {data_base + 32U, data_base + 40U,
                                           data_base + 48U};
        std::array<std::size_t, 3> from = {32U, 40U, 48U};
        at[site] = crossing;
        from[site] = crossing_offset;
        start.r[1] = at[0];
        start.r[2] = at[1];
        start.r[3] = at[2];
        Expected e;
        e.retired = program.size();
        e.regs = start;
        // ITTE EQ: the first two loads run when Z is set, the third when it
        // is clear; the add after the block always runs.
        if (flags != 0) {
          e.regs.r[4] = data_word(from[0]);
          e.regs.r[5] = data_word(from[1]);
        } else {
          e.regs.r[6] = data_word(from[2]);
        }
        const std::size_t last = from[flags != 0 ? 1 : 2];
        e.regs.r[8] = data_word(last + 4U);
        e.regs.r[9] = data_word(last + 8U);
        e.regs.r[7] = e.regs.r[5] + 1U;
        e.nzcv = flags;
        const auto before = aarch32::a32_library_exit_total();
        check(fixture, Isa::t32, offset, "slow_helper_in_an_it_block", start, e);
        const std::uint64_t reached = (flags != 0 ? site < 2 : site == 2) ? 1U : 0U;
        if (aarch32::a32_library_exit_total() - before != reached)
          fail(Isa::t32, offset, "slow_helper_in_an_it_block",
               "the helper ran for an instruction whose condition failed, or "
               "did not run for one that passed");
      }
    }
  }
  aarch32::count_a32_library_exits(false);
}

/* ---- Rows against the single-stepped control ----------------------------- */

/* Everything a run leaves that the guest, or the kernel on its behalf, can
 * see. */
struct Observed final {
  ExitReason reason{};
  std::size_t retired{};
  std::uint64_t fault_address{};
  bool fault_write{};
  bool fault_alignment{};
  std::uint32_t syndrome{};
  arm64::CpuState cpu{};
  std::vector<std::byte> data;
};

constexpr std::size_t data_pages = 3;

[[nodiscard]] Observed observe(Fixture &fixture, const arm64::CpuState &start,
                               bool single_step, std::size_t budget = 4096) {
  Observed o;
  o.cpu = start;
  // A single step retires one instruction and returns: step on to the exit.
  auto result = fixture.run(o.cpu, budget, single_step);
  std::size_t retired = result.retired_instructions;
  for (unsigned step = 0;
       single_step && result.reason == ExitReason::single_step && step < 256U; ++step) {
    result = fixture.run(o.cpu, budget, true);
    retired += result.retired_instructions;
  }
  o.reason = result.reason;
  o.retired = retired;
  o.syndrome = result.syndrome;
  if (result.reason == ExitReason::memory_fault) {
    o.fault_address = result.fault.address;
    o.fault_write = result.fault.access == ::uml::memory::MemoryAccess::write;
    o.fault_alignment = result.fault.alignment;
  }
  o.data = fixture.read_data(0, data_pages * guest_page);
  return o;
}

/* The first thing that differs between two runs, or nothing. */
[[nodiscard]] std::string difference(const Observed &a, const Observed &b) {
  char text[96];
  if (a.reason != b.reason)
    return "exit reason";
  if (a.retired != b.retired)
    return "retired instructions";
  if (a.fault_address != b.fault_address)
    return "fault address";
  if (a.fault_write != b.fault_write)
    return "fault direction";
  if (a.fault_alignment != b.fault_alignment || a.syndrome != b.syndrome)
    return "fault alignment or syndrome";
  for (unsigned i = 0; i < 31; ++i) {
    if (a.cpu.registers[i] != b.cpu.registers[i]) {
      std::snprintf(text, sizeof text, "r%u (%llx, control %llx)", i,
                    static_cast<unsigned long long>(a.cpu.registers[i]),
                    static_cast<unsigned long long>(b.cpu.registers[i]));
      return text;
    }
  }
  if (a.cpu.pc != b.cpu.pc) {
    std::snprintf(text, sizeof text, "program counter (%llx, control %llx)",
                  static_cast<unsigned long long>(a.cpu.pc),
                  static_cast<unsigned long long>(b.cpu.pc));
    return text;
  }
  if (a.cpu.nzcv != b.cpu.nzcv)
    return "flags";
  if (a.cpu.a32_itstate != b.cpu.a32_itstate)
    return "ITSTATE";
  if (std::memcmp(a.cpu.vectors.data(), b.cpu.vectors.data(),
                  sizeof a.cpu.vectors) != 0)
    return "vector registers";
  if (a.cpu.fpcr != b.cpu.fpcr || a.cpu.fpsr != b.cpu.fpsr)
    return "FPCR or FPSR";
  if (a.data != b.data)
    return "memory";
  return {};
}

/* Runs `start` natively and single-stepped from the same memory, aborts at
 * the first difference, and returns the native run. */
Observed match_the_control(Fixture &fixture, Isa isa, std::size_t offset,
                           const char *row, const std::string &what,
                           const arm64::CpuState &start,
                           const std::vector<std::byte> &memory,
                           bool restore_memory = true) {
  if (restore_memory)
    fixture.data_bytes(0, memory);
  const auto native = observe(fixture, start, false);
  if (restore_memory)
    fixture.data_bytes(0, memory);
  const auto control = observe(fixture, start, true);
  const auto why = difference(native, control);
  if (!why.empty())
    fail(isa, offset, row, what + ": " + why + " differs from the control");
  return native;
}

[[nodiscard]] std::vector<std::byte> data_image() {
  std::vector<std::byte> bytes(data_pages * guest_page);
  for (std::size_t i = 0; i < bytes.size(); ++i)
    bytes[i] = std::byte{pattern(i)};
  return bytes;
}

/* A start state: every register recognizable, and the vector file too. */
[[nodiscard]] arm64::CpuState start_of(Isa isa, std::uint64_t pc_key) {
  auto cpu = Fixture::task(isa == Isa::t32);
  cpu.pc = pc_key;
  const auto regs = initial();
  for (unsigned i = 0; i < 15; ++i)
    cpu.registers[i] = regs.r[i];
  for (unsigned v = 0; v < 32; ++v)
    for (unsigned b = 0; b < 16; ++b)
      cpu.vectors[v].bytes[b] = std::byte{static_cast<std::uint8_t>(v * 16 + b + 1)};
  return cpu;
}

[[nodiscard]] std::uint64_t key_at(Isa isa, std::uint32_t address) {
  return isa == Isa::t32 ? aarch32::t32_key(address) : aarch32::a32_key(address);
}

/* A load or store of a vector register (or, in T32, a table branch), with the
 * encoding of each instruction set. */
struct Transfer final {
  const char *name;
  std::uint32_t arm;
  std::array<std::uint16_t, 2> thumb;
  bool store;
};

void place_transfer(Fixture &fixture, Isa isa, std::size_t offset,
                    const Transfer &t) {
  if (isa == Isa::a32)
    fixture.code32(offset, {t.arm, 0xef00'0000U});
  else
    fixture.code16(offset, {t.thumb[0], t.thumb[1], 0xdf00});
}

/* A vector load or store whose access does not cross a page and finds no
 * translation, or none that it may write through, leaves for the slow helper
 * and faults there as the library does: the same address, direction,
 * registers, vectors and memory as single-stepping, and the same state when
 * the access does not fault. Each instruction runs from two blocks, in A32
 * and in T32.
 * Mutants: the fault of a VLDR or VSTR, of a VLDM or VSTM, and of a VLD1 or
 * VST1 is an undefined-instruction exit. */
void vector_faults_match_the_control(unsigned long generation) {
  const Transfer transfers[] = {
      {"vldr d0", 0xed91'0b00U, {0xed91, 0x0b00}, false},
      {"vstr d0", 0xed81'0b00U, {0xed81, 0x0b00}, true},
      {"vldr s0", 0xed91'0a00U, {0xed91, 0x0a00}, false},
      {"vstr s0", 0xed81'0a00U, {0xed81, 0x0a00}, true},
      {"vldmia {d0, d1}", 0xec91'0b04U, {0xec91, 0x0b04}, false},
      {"vstmia {d0, d1}", 0xec81'0b04U, {0xec81, 0x0b04}, true},
      {"vldmia! {d0, d1}", 0xecb1'0b04U, {0xecb1, 0x0b04}, false},
      {"vstmia! {d0, d1}", 0xeca1'0b04U, {0xeca1, 0x0b04}, true},
      {"vld1.32 {d0}", 0xf421'078fU, {0xf921, 0x078f}, false},
      {"vst1.32 {d0}", 0xf401'078fU, {0xf901, 0x078f}, true},
      {"vld1.8 {d0, d1}", 0xf421'0a0fU, {0xf921, 0x0a0f}, false},
      {"vst1.8 {d0, d1}", 0xf401'0a0fU, {0xf901, 0x0a0f}, true},
  };
  struct Where final {
    const char *name;
    std::uint32_t address;
    bool faults;
    bool stores_only;
  };
  const Where places[] = {
      {"mapped", data_base + 64U, false, false},
      {"unmapped", unmapped, true, false},
      {"read-only", read_only + 0x40U, true, true},
  };
  Fixture fixture{generation, 2, data_pages};
  fixture.map_code_alias(read_only);
  const auto memory = data_image();
  for (const auto isa : both) {
    for (const std::size_t offset : {std::size_t{0}, std::size_t{0x100}}) {
      for (const auto &t : transfers) {
        place_transfer(fixture, isa, offset, t);
        for (const auto &where : places) {
          if (where.stores_only && !t.store)
            continue;
          auto start = start_of(isa, key_at(isa, code_base + static_cast<std::uint32_t>(offset)));
          start.registers[1] = where.address;
          const std::string what = std::string{t.name} + " at " + where.name;
          const auto run =
              match_the_control(fixture, isa, offset, "vector_faults", what, start, memory);
          const auto reason = where.faults ? ExitReason::memory_fault
                                           : ExitReason::system_call;
          if (run.reason != reason ||
              (where.faults && (run.fault_address != where.address ||
                                run.fault_write != t.store ||
                                run.retired != 0U)))
            fail(isa, offset, "vector_faults",
                 what + ": the run does not fault as the row says");
        }
      }
    }
  }
}

/* TBB and TBH read their table through the same path: a table that is not
 * mapped faults at the table's address, with nothing retired, and one that is
 * mapped branches to the entry it holds, as single-stepping does.
 * Mutant: the fault of a table read is an undefined-instruction exit. */
void table_branch_faults_match_the_control(unsigned long generation) {
  struct Table final {
    const char *name;
    std::array<std::uint16_t, 2> thumb;
    unsigned scale;
  };
  const Table tables[] = {{"tbb [r0, r1]", {0xe8d0, 0xf001}, 1},
                          {"tbh [r0, r1, lsl #1]", {0xe8d0, 0xf011}, 2}};
  Fixture fixture{generation, 2, data_pages};
  auto memory = data_image();
  // Entry 3 of each table says to branch 8 halfwords on.
  const std::size_t table_at = 64;
  memory[table_at + 3] = std::byte{8};
  memory[table_at + 2 * 3] = std::byte{8};
  memory[table_at + 2 * 3 + 1] = std::byte{0};
  for (const std::size_t offset : {std::size_t{0}, std::size_t{0x100}}) {
    for (const auto &t : tables) {
      // The branch is at `offset`; the PC reads 4 on, and the target is 16
      // bytes after that, where an SVC is.
      fixture.code16(offset, {t.thumb[0], t.thumb[1]});
      fixture.code16(offset + 4U + 16U, {0xdf00});
      for (const bool mapped : {true, false}) {
        auto start = start_of(Isa::t32,
                              key_at(Isa::t32, code_base + static_cast<std::uint32_t>(offset)));
        start.registers[0] = mapped ? data_base + table_at : unmapped;
        start.registers[1] = 3;
        const std::string what = std::string{t.name} + (mapped ? " mapped" : " unmapped");
        const auto run = match_the_control(fixture, Isa::t32, offset, "table_branch_faults",
                                           what, start, memory);
        const bool faulted = run.reason == ExitReason::memory_fault;
        const auto expected_address =
            (mapped ? std::uint64_t{data_base + table_at} : std::uint64_t{unmapped}) +
            3U * t.scale;
        if (faulted == mapped || (faulted && run.fault_address != expected_address) ||
            (!faulted && run.reason != ExitReason::system_call))
          fail(Isa::t32, offset, "table_branch_faults",
               what + ": the control does not end as the row says");
      }
    }
  }
}

/* A load that faults inside an IT block leaves the program counter at that
 * load with the rest of the IT state, and the run resumed after the page is
 * there finishes as single-stepping finishes. The faulting load is each of the
 * three of ITTE EQ in turn, under each of the two conditions.
 * Mutant: the slow helper's ITSTATE is dropped. */
void it_block_fault_resumes(unsigned long generation) {
  Fixture fixture{generation, 2, data_pages};
  const auto memory = data_image();
  const std::vector<Insn> program = {itte_eq(), ldr(4, 1), ldr(5, 2), ldr(6, 3),
                                     add(7, 5, 1), svc()};
  for (const std::size_t offset : {std::size_t{0}, std::size_t{0x100}}) {
    place(fixture, Isa::t32, offset, program);
    for (const std::uint32_t flags : {flag_z, std::uint32_t{0}}) {
      for (unsigned site = 0; site < 3; ++site) {
        auto start = start_of(Isa::t32,
                              key_at(Isa::t32, code_base + static_cast<std::uint32_t>(offset)));
        start.registers[1] = data_base + 32U;
        start.registers[2] = data_base + 40U;
        start.registers[3] = data_base + 48U;
        start.registers[1 + site] = unmapped;
        start.nzcv = flags;
        const bool runs = flags != 0 ? site < 2 : site == 2;
        const std::string what = std::string{"load "} + std::to_string(site) +
                                 (flags != 0 ? ", Z set" : ", Z clear");
        fixture.data_bytes(0, memory);
        auto native = observe(fixture, start, false);
        fixture.data_bytes(0, memory);
        auto control = observe(fixture, start, true);
        if (auto why = difference(native, control); !why.empty())
          fail(Isa::t32, offset, "it_block_fault", what + ": " + why + " differs from the control");
        if ((native.reason == ExitReason::memory_fault) != runs ||
            (runs && (native.fault_address != unmapped || native.retired != 1U + site)))
          fail(Isa::t32, offset, "it_block_fault",
               what + ": the run does not fault as the row says");
        if (!runs)
          continue;
        // ITTE EQ at the first, second and third load: the state that the
        // instruction would run under (the condition, EQ or NE, and the rest
        // of the mask).
        const std::uint8_t it_at[3] = {0x06, 0x0c, 0x18};
        if (native.cpu.a32_itstate != it_at[site])
          fail(Isa::t32, offset, "it_block_fault",
               what + ": the ITSTATE at the fault is not the instruction's");
        // The page is there now: the fault left the key and the IT state
        // that finish the block.
        native.cpu.registers[1 + site] = data_base + 56U;
        control.cpu.registers[1 + site] = data_base + 56U;
        const auto native_end = observe(fixture, native.cpu, false);
        const auto control_end = observe(fixture, control.cpu, true);
        if (auto why = difference(native_end, control_end); !why.empty())
          fail(Isa::t32, offset, "it_block_fault",
               what + ", resumed: " + why + " differs from the control");
        if (native_end.reason != ExitReason::system_call)
          fail(Isa::t32, offset, "it_block_fault", what + ", resumed: no SVC");
      }
    }
  }
}

/* The slow helper's key is rebuilt from its top bits and the rest: a T32
 * program counter at or above 0x8000'0000 has a key bit above the PC's
 * word, which the rebuilt key must keep. A program runs from the kernel's
 * page of helpers at 0xffff'0000, in T32 and in A32, through a load that
 * crosses a page (the helper retires it and the block goes on) and one that
 * faults.
 * Mutant: the key the slow tail is given is cut to 32 bits. */
void high_pc_through_the_slow_tail(unsigned long generation) {
  Fixture fixture{generation, 2, data_pages};
  fixture.map_code_alias(0xffff'0000U);
  const auto memory = data_image();
  const std::uint32_t crossing =
      data_base + static_cast<std::uint32_t>(guest_page) - 4U;
  std::size_t offset = 0x40;
  for (const auto isa : both) {
    for (const bool faults : {false, true}) {
      const std::vector<Insn> program = {mov(0, 1), ldm3(4, 1), ldm3(5, 2),
                                         add(7, 5, 1), svc()};
      /* The bytes to the third instruction and past the SVC: T32's LDM is
       * a word. */
      const std::uint32_t third = isa == Isa::a32 ? 8U : 6U;
      const std::uint32_t end = isa == Isa::a32 ? 20U : 14U;
      place(fixture, isa, offset, program);
      auto start = start_of(isa, key_at(isa, 0xffff'0000U + static_cast<std::uint32_t>(offset)));
      start.registers[1] = crossing;
      start.registers[2] = faults ? unmapped : data_base + 16U;
      const std::string what = faults ? "the crossing load, then a fault"
                                      : "the crossing load";
      const auto run = match_the_control(fixture, isa, offset, "high_pc", what, start, memory);
      const auto at = 0xffff'0000U + static_cast<std::uint32_t>(offset);
      if (faults) {
        if (run.reason != ExitReason::memory_fault || run.retired != 2U ||
            run.cpu.pc != key_at(isa, at + third))
          fail(isa, offset, "high_pc", what + ": the fault is not at the third instruction");
      } else if (run.reason != ExitReason::system_call || run.retired != 5U ||
                 run.cpu.pc != key_at(isa, at + end)) {
        fail(isa, offset, "high_pc", what + ": the program did not run to its SVC");
      }
      offset += 0x40;
    }
  }
}

/* The shared frame that loads the kept registers is the emitter's only for an
 * extended frame and no host SME mode. Asked for with a host SME mode, or
 * without the extended frame, the emitter is invalid and finish() returns no
 * translation (the executor then runs the instruction on its own), where it
 * would have emitted an inline frame for a body that expects the fifteen
 * registers loaded. The valid combination starts with the word that points
 * the shared routine at the body, and the frames that load nothing keep their
 * inline frame in the same cases.
 * Mutant: the emitter does not check the combination. */
void kept_frame_needs_what_loads_it() {
  using ::uml::cpu::arm64::Arm64Emitter;
  using Frame = Arm64Emitter::SharedFrame;
  const auto first_word = [](Frame frame, bool extended, std::uint8_t sme_mode) {
    ::uml::cpu::arm64::jit::CompileArena arena{64U * 1024U};
    Arm64Emitter emitter{std::size_t{1} << 18U, &arena};
    emitter.set_extended_frame(extended);
    emitter.set_sme_host_mode(sme_mode);
    emitter.set_shared_frame(frame);
    emitter.prologue();
    emitter.epilogue();
    const auto words = emitter.finish();
    return words.empty() ? std::uint32_t{0} : words.front();
  };
  constexpr std::uint32_t adr_x3_body = 0x1000'0063U;
  if (first_word(Frame::kept, true, 0) != adr_x3_body)
    fail(Isa::a32, 0, "kept_frame", "the valid combination did not translate");
  if (first_word(Frame::kept, true, 1) != 0U)
    fail(Isa::a32, 0, "kept_frame", "a host SME mode was accepted");
  if (first_word(Frame::kept, false, 0) != 0U)
    fail(Isa::a32, 0, "kept_frame", "a frame that is not extended was accepted");
  if (first_word(Frame::plain, true, 1) == 0U ||
      first_word(Frame::plain, false, 0) == 0U ||
      first_word(Frame::none, true, 1) == 0U)
    fail(Isa::a32, 0, "kept_frame", "a frame that needs nothing was refused");
}

/* A block that has changed vector registers runs a memory access: the access
 * is served, or leaves for the slow helper, with every changed register
 * written back, as single-stepping does. The changed registers are one, three,
 * four (more than one word of the record holds), seven and all sixteen Q
 * registers. The accesses are a load and a store that are served, one that
 * faults, loads that cross a page and are served, a store that crosses one
 * (the helper runs it and the block goes on, reading the registers from
 * CpuState), a vector load that crosses into an unmapped page, and an
 * instruction that goes to the helper with no memory access (QADD8).
 * Mutants: the routine writes nothing back; it writes a register to the wrong
 * place; a list ends after one word; the record of an instruction without an
 * access lists no vectors. */
void dirty_vectors_at_a_site(unsigned long generation) {
  struct Access final {
    const char *name;
    std::uint32_t arm;
    std::array<std::uint16_t, 2> thumb;
    unsigned thumb_units;
    std::uint32_t address;
    bool faults;
    std::uint32_t fault_address;
  };
  /* vadd.i32 qN, qN, qN. T32 differs from A32 in the upper byte alone. */
  constexpr std::array<std::uint32_t, 16> add_q{
      0xf220'0840U, 0xf222'2842U, 0xf224'4844U, 0xf226'6846U,
      0xf228'8848U, 0xf22a'a84aU, 0xf22c'c84cU, 0xf22e'e84eU,
      0xf260'08e0U, 0xf262'28e2U, 0xf264'48e4U, 0xf266'68e6U,
      0xf268'88e8U, 0xf26a'a8eaU, 0xf26c'c8ecU, 0xf26e'e8eeU};
  constexpr std::uint32_t page = static_cast<std::uint32_t>(guest_page);
  constexpr std::uint32_t end = data_base + data_pages * page;
  const Access accesses[] = {
      {"ldr r4, [r1]", 0xe591'4000U, {0x680c}, 1, data_base + 64U, false, 0},
      {"str r4, [r1]", 0xe581'4000U, {0x600c}, 1, data_base + 64U, false, 0},
      {"ldr r4, [r1] unmapped", 0xe591'4000U, {0x680c}, 1, unmapped, true, unmapped},
      {"ldr r4, [r1] crossing", 0xe591'4000U, {0x680c}, 1, data_base + page - 2U, false, 0},
      {"vld1.8 {d20, d21}, [r1] crossing", 0xf461'4a0fU, {0xf961, 0x4a0f}, 2,
       data_base + page - 8U, false, 0},
      {"vld1.8 {d20, d21}, [r1] into unmapped", 0xf461'4a0fU, {0xf961, 0x4a0f}, 2,
       end - 8U, true, end},
      {"str r4, [r1] crossing", 0xe581'4000U, {0x600c}, 1, data_base + page - 2U, false, 0},
      {"qadd8 r4, r5, r6", 0xe625'4f96U, {0xfa85, 0xf416}, 2, data_base + 64U, false, 0},
  };
  Fixture fixture{generation, 3, data_pages};
  const auto memory = data_image();
  std::size_t offset = 0x40;
  for (const auto isa : both) {
    for (const unsigned dirty : {1U, 3U, 4U, 7U, 16U}) {
      for (const auto &access : accesses) {
        /* vadd.i32 qN, qN, qN for N below `dirty`, the access, the move that
         * shows the block went on, and svc #0. */
        std::size_t at = offset;
        for (unsigned q = 0; q < dirty; ++q) {
          const std::uint32_t arm = add_q[q];
          if (isa == Isa::a32) {
            fixture.code32(at, {arm});
            at += 4;
          } else {
            fixture.code16(at, {static_cast<std::uint16_t>(0xef00U | (arm >> 16 & 0xffU)),
                                static_cast<std::uint16_t>(arm)});
            at += 4;
          }
        }
        if (isa == Isa::a32) {
          fixture.code32(at, {access.arm, 0xe3a0'7001U, 0xef00'0000U});
        } else {
          if (access.thumb_units == 1) {
            fixture.code16(at, {access.thumb[0], 0x2701, 0xdf00});
          } else {
            fixture.code16(at, {access.thumb[0], access.thumb[1], 0x2701, 0xdf00});
          }
        }
        auto start = start_of(isa, key_at(isa, code_base + static_cast<std::uint32_t>(offset)));
        start.registers[1] = access.address;
        const std::string what =
            std::to_string(dirty) + " changed registers, " + access.name;
        const auto run = match_the_control(fixture, isa, offset, "dirty_vectors",
                                           what, start, memory);
        const auto reason =
            access.faults ? ExitReason::memory_fault : ExitReason::system_call;
        if (run.reason != reason ||
            (access.faults && run.fault_address != access.fault_address) ||
            (!access.faults && run.retired != dirty + 3U))
          fail(isa, offset, "dirty_vectors",
               what + ": the run does not end as the row says");
        offset += 0x80;
      }
    }
  }
}

/* A load across two pages that both have a read translation stays in the
 * translation: it reads from the two mappings where they are neighbours in
 * the host, and from the staging area where they are not. The data pages lie
 * in host order and the page behind them is the first one again, so the last
 * boundary's neighbours are apart. The single-stepped control, whose scalar
 * loads leave for the library, says what each reads or where it faults, and a
 * second run of a load that did not fault leaves the translation not at all.
 * A store across the pages is not served, even with both read translations
 * there: it would write where the loads read.
 * Mutants: a neighbour's delta is used for both pages; the staging area is
 * read at another offset; the second page is not probed; a load wider than
 * eight bytes is staged from its first and last eight; eight bytes or fewer
 * are staged through V0 to V3; a store is served as a load is. */
void crossing_loads_are_served(unsigned long generation) {
  struct Load final {
    const char *name;
    std::uint32_t arm;
    std::array<std::uint16_t, 2> thumb;
    unsigned thumb_units;
    /* The bytes of the access that lie before the boundary. */
    std::array<std::uint32_t, 3> before;
  };
  const Load loads[] = {
      {"ldr r4, [r1]", 0xe591'4000U, {0x680c}, 1, {1, 2, 3}},
      {"ldrh r4, [r1]", 0xe1d1'40b0U, {0x880c}, 1, {1, 1, 1}},
      {"ldrsh r4, [r1]", 0xe1d1'40f0U, {0xf9b1, 0x4000}, 2, {1, 1, 1}},
      {"ldrd r4, r5, [r1]", 0xe1c1'40d0U, {0xe9d1, 0x4500}, 2, {4, 4, 4}},
      {"ldm r1, {r4, r5}", 0xe891'0030U, {0xe891, 0x0030}, 2, {4, 4, 4}},
      {"vldr d16, [r1]", 0xedd1'0b00U, {0xedd1, 0x0b00}, 2, {4, 4, 4}},
      {"vld1.8 {d20, d21}, [r1]", 0xf461'4a0fU, {0xf961, 0x4a0f}, 2, {1, 8, 15}},
      {"vld1.32 {d16-d19}, [r1]", 0xf461'028fU, {0xf961, 0x028f}, 2, {3, 16, 31}},
  };
  constexpr std::uint32_t page = static_cast<std::uint32_t>(guest_page);
  constexpr std::uint32_t apart = data_base + data_pages * page;
  /* The last two have a page missing: behind the alias, and before the data. */
  constexpr std::array<std::uint32_t, 4> boundaries{data_base + page, apart,
                                                    apart + page, data_base};
  Fixture fixture{generation, 2, data_pages};
  fixture.map_data_alias(apart, 0);
  const auto memory = data_image();
  aarch32::reset_a32_library_exits();
  aarch32::count_a32_library_exits(true);
  std::size_t offset = 0;
  for (const auto isa : both) {
    for (const auto &load : loads) {
      for (const std::uint32_t boundary : boundaries) {
        /* The load, the move that shows the block went on, and svc #0. */
        if (isa == Isa::a32)
          fixture.code32(offset, {load.arm, 0xe3a0'7001U, 0xef00'0000U});
        else if (load.thumb_units == 1)
          fixture.code16(offset, {load.thumb[0], 0x2701, 0xdf00});
        else
          fixture.code16(offset, {load.thumb[0], load.thumb[1], 0x2701, 0xdf00});
        const bool faults = boundary == apart + page || boundary == data_base;
        auto start = start_of(isa, key_at(isa, code_base + static_cast<std::uint32_t>(offset)));
        for (const std::uint32_t before : load.before) {
          start.registers[1] = boundary - before;
          const std::string what = std::string{load.name} + ", " +
                                   std::to_string(before) + " bytes before " +
                                   std::to_string(boundary);
          const auto run = match_the_control(fixture, isa, offset, "crossing_loads",
                                             what, start, memory);
          if (run.reason != (faults ? ExitReason::memory_fault : ExitReason::system_call))
            fail(isa, offset, "crossing_loads", what + ": the run does not end as the row says");
          const auto exits = aarch32::a32_library_exit_total();
          if (!faults && (observe(fixture, start, false).reason != ExitReason::system_call ||
                          aarch32::a32_library_exit_total() != exits))
            fail(isa, offset, "crossing_loads", what + ": the load left the translation");
        }
        offset += 0x20;
      }
    }
    /* A load from either side gives both pages a read translation; the store
     * then crosses the boundary between them. */
    for (const std::uint32_t boundary : {boundaries[0], boundaries[1]}) {
      if (isa == Isa::a32)
        fixture.code32(offset, {0xe592'5000U, 0xe593'6000U, 0xe581'4000U, 0xef00'0000U});
      else
        fixture.code16(offset, {0x6815, 0x681e, 0x600c, 0xdf00});
      auto start = start_of(isa, key_at(isa, code_base + static_cast<std::uint32_t>(offset)));
      start.registers[1] = boundary - 2U;
      start.registers[2] = boundary - 16U;
      start.registers[3] = boundary + 8U;
      const std::string what = "str r4, [r1] across " + std::to_string(boundary);
      const auto run = match_the_control(fixture, isa, offset, "crossing_loads", what,
                                         start, memory);
      if (run.reason != ExitReason::system_call)
        fail(isa, offset, "crossing_loads", what + ": the run does not end as the row says");
      offset += 0x20;
    }
    /* VLDR keeps S0 in one of V0 to V3, which a scalar load across pages that
     * are apart leaves alone: vldr s0, [r2]; ldr r6, [r3]; ldr r4, [r1];
     * vmov.f32 s2, s0. */
    if (isa == Isa::a32)
      fixture.code32(offset, {0xed92'0a00U, 0xe593'6000U, 0xe591'4000U,
                              0xeeb0'1a40U, 0xef00'0000U});
    else
      fixture.code16(offset, {0xed92, 0x0a00, 0x681e, 0x680c, 0xeeb0, 0x1a40, 0xdf00});
    auto start = start_of(isa, key_at(isa, code_base + static_cast<std::uint32_t>(offset)));
    start.registers[1] = apart - 2U;
    start.registers[2] = apart - 16U;
    start.registers[3] = apart + 8U;
    const std::string what = "s0 kept over ldr r4, [r1] across pages apart";
    const auto run = match_the_control(fixture, isa, offset, "crossing_loads", what,
                                       start, memory);
    const auto exits = aarch32::a32_library_exit_total();
    if (run.reason != ExitReason::system_call ||
        observe(fixture, start, false).reason != ExitReason::system_call ||
        aarch32::a32_library_exit_total() != exits)
      fail(isa, offset, "crossing_loads", what + ": the load left the translation");
    offset += 0x20;
  }
  aarch32::count_a32_library_exits(false);
}

} // namespace

int main(int argc, char **argv) {
  const char *const only = argc > 1 ? argv[1] : nullptr;
#define ROW(call)                                                            \
  do {                                                                       \
    if (only == nullptr || std::strstr(#call, only) != nullptr)              \
      call;                                                                  \
  } while (false)
  const uml::testing::RuntimeTestRoute runtime_route;
  require(jit_available() == 1);
  ROW(fault_state(0x1a32'0b01));
  ROW(slow_helper_sites(0x1a32'0b02));
  ROW(refill_sites(0x1a32'0b03));
  ROW(read_only_page(0x1a32'0b04));
  ROW(displaced_read_does_not_serve_a_store(0x1a32'0b0e));
  ROW(displaced_read_serves_a_load(0x1a32'0b10));
  ROW(crossing_loads_are_served(0x1a32'0b11));
  ROW(write_back_after_a_link(0x1a32'0b05));
  ROW(every_exit_writes_back(0x1a32'0b06, false));
  ROW(every_exit_writes_back(0x1a32'0b08, true));
  ROW(refill_keeps_the_flags(0x1a32'0b09));
  ROW(slow_helper_in_an_it_block(0x1a32'0b07));
  ROW(vector_faults_match_the_control(0x1a32'0b0a));
  ROW(table_branch_faults_match_the_control(0x1a32'0b0b));
  ROW(it_block_fault_resumes(0x1a32'0b0c));
  ROW(high_pc_through_the_slow_tail(0x1a32'0b0d));
  ROW(dirty_vectors_at_a_site(0x1a32'0b0f));
  ROW(kept_frame_needs_what_loads_it());
#undef ROW
  std::puts("arm64-jit-a32-shared-exits: ok");
  return 0;
}
