// SPDX-License-Identifier: GPL-2.0-or-later
/* A chain of AArch32 blocks that fills the code arena while it runs: the
 * cache is cleared in the middle of the chain and the block that did not fit
 * is translated again where the arena starts, with every shared tail (the slow
 * helper, the refill of the TLB, the write-back of the kept registers) at
 * another place than before. Each block loads across a page, stores to a page
 * that needs a refill and branches on; the last one faults. The chain ends as
 * single-stepping ends, with the same registers, memory and fault, in A32 and
 * in T32.
 *
 * The same executor then runs the chain a second time, which looks up again
 * the blocks and the links that the clears dropped and ends as the first pass
 * did.
 *
 * The arena is the smallest in which the blocks are still translated whole,
 * and that is found, not written down: the first bytes of any arena of the
 * executor are the thunk of v2's units, which the blocks do not use, and its
 * size and the size of a block's code each decide what is left for the blocks.
 * An arena with room for no whole block runs the chain one instruction a
 * dispatch and shows nothing of the clear. */
#include "jit_test_support.hpp"
#include "runtime_test_route.hpp"

#include "cpu/arm64/aarch32/guest_key.hpp"
#include "cpu/arm64/cpu_state.hpp"
#include "cpu/arm64/jit/jit_executor.hpp"
#include "cpu/arm64/jit/v2/v2_runtime.hpp"
#include "memory/static_guest_memory.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>
#include <string>
#include <utility>
#include <vector>

using namespace uml::emulator::tests;

namespace {

namespace arm64 = ::uml::cpu::arm64;
namespace key = ::uml::cpu::arm64::aarch32;
using ::uml::cpu::EngineEvent;
using ::uml::cpu::arm64::JitExecutor;
using ::uml::cpu::arm64::JitExecutorDiagnosticsOptions;

constexpr std::size_t page = DARWIN_UML_GUEST_PAGE_SIZE;
constexpr std::uint32_t base = 0x00f0'0000U;
/* Pages 0 to 3 hold the code; the load crosses the end of page 4, and the
 * stores go to page 6. */
constexpr std::size_t region_pages = 8;
constexpr std::size_t data_page = 4;
constexpr std::uint32_t unmapped = 0x6000'0000U;
constexpr std::size_t blocks = 360;
constexpr std::size_t stride = 0x20;
/* The arena is sought from the thunk up in steps of this many bytes (a block
 * starts on 16), on a chain of this many blocks, and given up at this much
 * room above the thunk. */
constexpr std::size_t room_step = 16;
constexpr std::size_t probe_blocks = 8;
constexpr std::size_t room_limit = 16U * 1024U;

/* The region, writable and executable, in a generation of its own. */
class Region final {
public:
  explicit Region(unsigned long generation)
      : generation_{generation}, backing_{region_pages},
        mapping_{generation, base, backing_, region_pages} {}
  void put32(std::size_t offset, std::uint32_t word) { backing_.put32(offset, word); }
  void put16(std::size_t offset, std::uint16_t half) {
    backing_.put(offset, std::as_bytes(std::span{&half, 1}));
  }
  void put(std::size_t offset, std::span<const std::byte> bytes) {
    backing_.put(offset, bytes);
  }
  [[nodiscard]] std::vector<std::byte> get(std::size_t offset, std::size_t size) const {
    std::vector<std::byte> bytes(size);
    backing_.get(offset, bytes);
    return bytes;
  }
  [[nodiscard]] unsigned long generation() const noexcept { return generation_; }

private:
  unsigned long generation_;
  JitBacking backing_;
  JitMapping mapping_;
};

/* Block k of `count`: a load across the end of page 4, a count, a store to
 * page 6 and a branch to block k + 1; the last block loads from an address
 * nothing maps. */
void write_chain(Region &region, bool thumb, std::size_t count) {
  for (std::size_t k = 0; k < count; ++k) {
    const std::size_t at = k * stride;
    const bool last = k + 1 == count;
    if (!thumb) {
      std::vector<std::uint32_t> words;
      if (last) {
        words = {0xe593'7000U, 0xef00'0000U}; // ldr r7, [r3]; svc
      } else {
        const auto offset =
            static_cast<std::uint32_t>(
                (static_cast<std::ptrdiff_t>(stride) - 12 - 8) / 4) &
            0x00ff'ffffU;
        words = {0xe591'4000U, // ldr r4, [r1]
                 0xe285'5001U, // add r5, r5, #1
                 0xe582'4000U | static_cast<std::uint32_t>(k % 8U) * 4U, // str r4, [r2, #..]
                 0xea00'0000U | offset};                                 // b next
      }
      for (std::size_t i = 0; i < words.size(); ++i)
        region.put32(at + 4 * i, words[i]);
    } else {
      std::vector<std::uint16_t> halves;
      if (last) {
        halves = {0x681f, 0xdf00}; // ldr r7, [r3]; svc
      } else {
        const auto offset =
            static_cast<std::uint16_t>(
                (static_cast<std::ptrdiff_t>(stride) - 6 - 4) / 2) &
            0x7ffU;
        halves = {0x680c, // ldr r4, [r1]
                  0x3501, // adds r5, #1
                  static_cast<std::uint16_t>(
                      0x6014U | static_cast<std::uint32_t>(k % 8U) << 6U), // str r4, [r2, #..]
                  static_cast<std::uint16_t>(0xe000U | offset)};           // b next
      }
      for (std::size_t i = 0; i < halves.size(); ++i)
        region.put16(at + 2 * i, halves[i]);
    }
  }
}

/* The chain with a side exit in each block: a conditional forward branch over
 * the store, taken for every other count, so a block both leaves through it and
 * runs past it. The last block of `count` faults in its middle. */
void write_side_exit_chain(Region &region, bool thumb, std::size_t count) {
  for (std::size_t k = 0; k < count; ++k) {
    const std::size_t at = k * stride;
    const bool last = k + 1 == count;
    const auto slot = static_cast<std::uint32_t>(k % 8U);
    if (!thumb) {
      std::vector<std::uint32_t> words;
      if (last) {
        words = {0xe285'5001U,               // add r5, r5, #1
                 0xe582'4000U | slot * 4U,   // str r4, [r2, #..]
                 0xe593'7000U,               // ldr r7, [r3]
                 0xe285'5001U, 0xef00'0000U}; // add r5, r5, #1; svc
      } else {
        const auto offset =
            static_cast<std::uint32_t>(
                (static_cast<std::ptrdiff_t>(stride) - 20 - 8) / 4) &
            0x00ff'ffffU;
        words = {0xe591'4000U,             // ldr r4, [r1]
                 0xe285'5001U,             // add r5, r5, #1
                 0xe315'0001U,             // tst r5, #1
                 0x1a00'0000U,             // bne over the store
                 0xe582'4000U | slot * 4U, // str r4, [r2, #..]
                 0xea00'0000U | offset};   // b next
      }
      for (std::size_t i = 0; i < words.size(); ++i)
        region.put32(at + 4 * i, words[i]);
    } else {
      std::vector<std::uint16_t> halves;
      if (last) {
        halves = {0x3501, // adds r5, #1
                  // str r4, [r2, #..]
                  static_cast<std::uint16_t>(0x6014U | slot << 6U),
                  0x681f,         // ldr r7, [r3]
                  0x3501, 0xdf00}; // adds r5, #1; svc
      } else {
        const auto offset =
            static_cast<std::uint16_t>(
                (static_cast<std::ptrdiff_t>(stride) - 10 - 4) / 2) &
            0x7ffU;
        halves = {0x680c, // ldr r4, [r1]
                  0x3501, // adds r5, #1
                  0x07e8, // lsls r0, r5, #31
                  0xd100, // bne over the store
                  // str r4, [r2, #..]
                  static_cast<std::uint16_t>(0x6014U | slot << 6U),
                  static_cast<std::uint16_t>(0xe000U | offset)};    // b next
      }
      for (std::size_t i = 0; i < halves.size(); ++i)
        region.put16(at + 2 * i, halves[i]);
    }
  }
}

/* One dispatch: the guest address it began at and what it retired. */
struct Dispatch final {
  std::uint32_t from{};
  std::size_t executed{};
};

struct Result final {
  EngineEvent event{};
  arm64::CpuState cpu{};
  std::size_t retired{};
  std::uint64_t fault_address{};
  bool fault_alignment{};
  ::uml::memory::Access fault_access{};
  std::vector<std::byte> data;
  std::uint64_t arena_resets{};
  unsigned multiword_dispatches_after_reset{};
  std::vector<Dispatch> after_reset;
};

/* One pass of the chain, and with `again` a second one from the same registers
 * and memory, on the translations and links the first left behind. */
[[nodiscard]] Result run_chain(Region &region, bool thumb, bool single_step,
                               std::size_t arena_bytes,
                               Result *again = nullptr) {
  JitExecutor executor{
      arm64::JitExecutorOptions{},
      JitExecutorDiagnosticsOptions{.code_arena_size = arena_bytes}};
  ::uml::memory::StaticGuestMemory memory;
  arm64::CpuState cpu{};
  const auto start = [&] {
    cpu = {};
    cpu.a32 = 1;
    cpu.pc = thumb ? key::t32_key(base) : key::a32_key(base);
    cpu.registers[1] =
        base + (data_page + 1U) * static_cast<std::uint32_t>(page) - 2U;
    cpu.registers[2] =
        base + (data_page + 2U) * static_cast<std::uint32_t>(page);
    cpu.registers[3] = unmapped;
    for (unsigned r = 6; r < 15; ++r)
      cpu.registers[r] = 0x100U + r;
    cpu.registers[13] =
        base + (data_page + 2U) * static_cast<std::uint32_t>(page) + 0x800U;
  };
  const auto pass = [&] {
    Result result;
    result.event = EngineEvent::continued;
    for (unsigned dispatch = 0;
         dispatch < 100000U && result.event == EngineEvent::continued;
         ++dispatch) {
      std::size_t executed = 0;
      const std::uint32_t from = key::key_pc(cpu.pc);
      result.event = executor.run_a32_block(cpu, memory, region.generation(),
                                            executed);
      result.retired += executed;
      result.arena_resets =
          executor.cache_validation_diagnostics().arena_resets;
      if (result.arena_resets != 0) {
        result.after_reset.push_back({from, executed});
        if (executed > 1)
          ++result.multiword_dispatches_after_reset;
      }
    }
    result.cpu = cpu;
    result.fault_address = executor.fault_address();
    result.fault_alignment = executor.fault_alignment();
    result.fault_access = executor.fault_access();
    result.data = region.get(data_page * page, 3U * page);
    return result;
  };
  start();
  require(executor.begin_execution(region.generation(), cpu.pc));
  executor.set_single_step(single_step);
  const auto initial = region.get(data_page * page, 3U * page);
  auto result = pass();
  if (again != nullptr) {
    region.put(data_page * page, initial);
    start();
    *again = pass();
  }
  executor.end_execution();
  return result;
}

[[noreturn]] void fail(const char *test, bool thumb, const std::string &what) {
  std::fprintf(stderr, "%s (%s): %s\n", test, thumb ? "T32" : "A32",
               what.c_str());
  std::abort();
}

/* What a chain's memory is before any block runs. */
[[nodiscard]] std::vector<std::byte> chain_memory() {
  std::vector<std::byte> memory(3U * page);
  for (std::size_t i = 0; i < memory.size(); ++i)
    memory[i] = std::byte{static_cast<std::uint8_t>(i * 7U + 3U)};
  return memory;
}

/* The bytes at the start of an arena that are the thunk, up to the 16 that
 * the first block starts on. */
[[nodiscard]] std::size_t thunk_bytes() noexcept {
  return (::uml::cpu::arm64::jit::v2::thunk_words().size_bytes() + 15U) &
         ~std::size_t{15};
}

/* After a reset, the blocks of a chain of `count` of them are translated
 * whole again: most dispatches go on past one instruction (an arena with no
 * room for a block runs it one instruction at a time). */
[[nodiscard]] bool resumes_multiword(const Result &run, std::size_t count) {
  return run.arena_resets != 0 &&
         run.multiword_dispatches_after_reset >= count / 2U;
}

/* A side exit that was forgotten leaves two ordinary exits with the same
 * effects, so a dispatch after a reset has to show the one translation: in an
 * odd block, where the BNE is not taken, from the BNE or before (the crossing
 * load may return ahead of the rest) through the branch after the store,
 * instructions 0 to 5. */
[[nodiscard]] bool runs_past_the_bne(const Result &run, bool thumb,
                                     std::size_t count) {
  const std::uint32_t unit = thumb ? 2U : 4U;
  return std::ranges::any_of(run.after_reset, [&](const Dispatch &d) {
    const std::size_t at = d.from - base;
    const std::size_t block = at / stride, first = at % stride / unit;
    return block % 2U == 1U && block + 1U < count && first <= 3U &&
           d.executed == 6U - first;
  });
}

/* The smallest arena (the thunk and a multiple of room_step bytes) in which
 * `accepts` takes the run of a short chain that `write` makes; zero when no
 * arena up to room_limit bytes above the thunk is. */
template <typename Write, typename Accepts>
[[nodiscard]] std::size_t least_arena(unsigned long generation, bool thumb,
                                      Write write, Accepts accepts) {
  Region region{generation};
  const auto memory = chain_memory();
  write(region, thumb, probe_blocks);
  for (std::size_t room = room_step; room <= room_limit; room += room_step) {
    region.put(data_page * page, memory);
    const auto arena = thunk_bytes() + room;
    if (accepts(run_chain(region, thumb, false, arena), probe_blocks))
      return arena;
  }
  return 0;
}

/* The arenas the chain runs in: the least that serves, and one with twice its
 * room, which puts the blocks at other offsets of the arena. */
[[nodiscard]] std::array<std::size_t, 2> arenas_from(std::size_t least) {
  return {least, thunk_bytes() + 2U * (least - thunk_bytes())};
}

/* The chain runs natively with a small arena that it fills, and
 * single-stepped, from the same memory.
 * The small arena must resume multi-instruction dispatches after recycling. */
void cache_clear_moves_the_tails(unsigned long generation) {
  constexpr const char *name = "cache_clear_moves_the_tails";
  unsigned long id = generation;
  for (const bool thumb : {false, true}) {
    const auto least = least_arena(id++, thumb, write_chain, resumes_multiword);
    if (least == 0)
      fail(name, thumb, "no arena runs the blocks whole after a reset");
    Region region{id++};
    const auto memory = chain_memory();
    region.put(data_page * page, memory);
    write_chain(region, thumb, blocks);
    // The arena holds a block or two of these, not three hundred and sixty,
    // so the cache is cleared in the middle of the chain (and again); the
    // whole run's has room for them all.
    const auto whole = run_chain(region, thumb, false, 0U);
    region.put(data_page * page, memory);
    const auto control = run_chain(region, thumb, true, 0U);
    if (whole.arena_resets != 0)
      fail(name, thumb, "the full arena reset during the control");
    const auto fault_pc = static_cast<std::uint32_t>(base + (blocks - 1U) * stride);
    const auto tagged_fault_pc = thumb ? key::t32_key(fault_pc) : key::a32_key(fault_pc);
    auto expected = memory;
    for (std::size_t slot = 0; slot < 8; ++slot)
      std::memcpy(expected.data() + 2U * page + 4U * slot,
                  memory.data() + page - 2U, 4U);
    for (const auto arena : arenas_from(least)) {
      region.put(data_page * page, memory);
      Result again;
      const auto native = run_chain(region, thumb, false, arena, &again);
      if (native.arena_resets == 0)
        fail(name, thumb, "the small arena did not reset");
      if (!resumes_multiword(native, blocks))
        fail(name, thumb,
             "the arena did not resume multi-instruction dispatches after reset");
      for (const auto *run : {&native, &std::as_const(again), &whole}) {
        if (run->event != EngineEvent::memory_fault ||
            control.event != EngineEvent::memory_fault)
          fail(name, thumb, "the chain did not end in the fault");
        if (run->fault_address != unmapped ||
            run->fault_address != control.fault_address ||
            run->fault_alignment ||
            run->fault_alignment != control.fault_alignment ||
            run->fault_access != control.fault_access ||
            run->fault_access != ::uml::memory::Access::read)
          fail(name, thumb, "the fault differs from the control");
        if (run->retired != control.retired || run->retired != 4U * (blocks - 1U))
          fail(name, thumb, "the instructions retired differ from the control");
        if (run->cpu.registers != control.cpu.registers ||
            run->cpu.pc != control.cpu.pc || run->cpu.pc != tagged_fault_pc ||
            run->cpu.nzcv != control.cpu.nzcv)
          fail(name, thumb, "the registers differ from the control");
        if (run->cpu.registers[5] != blocks - 1U)
          fail(name, thumb, "a block of the chain was skipped or run twice");
        if (run->data != expected || run->data != control.data)
          fail(name, thumb, "the chain did not preserve the expected memory");
      }
    }
  }
}

/* Side exits are recorded on a translation; a cleared cache drops it, and the
 * block that is translated again must leave and go on as before. */
void side_exits_survive_a_cache_clear(unsigned long generation) {
  constexpr const char *name = "side_exits_survive_a_cache_clear";
  unsigned long id = generation;
  for (const bool thumb : {false, true}) {
    const auto least = least_arena(
        id++, thumb, write_side_exit_chain,
        [thumb](const Result &run, std::size_t count) {
          return run.arena_resets != 0 && runs_past_the_bne(run, thumb, count);
        });
    if (least == 0)
      fail(name, thumb, "no arena runs on past the BNE after a reset");
    Region region{id++};
    const auto memory = chain_memory();
    region.put(data_page * page, memory);
    write_side_exit_chain(region, thumb, blocks);
    const auto control = run_chain(region, thumb, true, 0U);
    for (const auto arena : arenas_from(least)) {
      region.put(data_page * page, memory);
      Result again;
      const auto native = run_chain(region, thumb, false, arena, &again);
      if (native.arena_resets == 0)
        fail(name, thumb, "the small arena did not reset");
      for (const auto *run : {&native, &std::as_const(again)}) {
        if (run->event != EngineEvent::memory_fault ||
            control.event != EngineEvent::memory_fault)
          fail(name, thumb, "the chain did not end in the fault");
        if (run->fault_address != unmapped ||
            run->fault_address != control.fault_address ||
            run->fault_access != control.fault_access)
          fail(name, thumb, "the fault differs from the control");
        if (run->retired != control.retired)
          fail(name, thumb, "the instructions retired differ");
        if (run->cpu.registers != control.cpu.registers ||
            run->cpu.pc != control.cpu.pc ||
            run->cpu.nzcv != control.cpu.nzcv)
          fail(name, thumb, "the registers differ from the control");
        if (run->cpu.registers[5] != blocks)
          fail(name, thumb, "the faulting block did not run to the fault");
        if (run->data != control.data)
          fail(name, thumb, "the memory differs from the control");
      }
      if (!runs_past_the_bne(native, thumb, blocks))
        fail(name, thumb, "no dispatch after a reset ran on past the BNE");
    }
  }
}

} // namespace

int main(int argc, char **argv) {
  const char *const only = argc > 1 ? argv[1] : nullptr;
  const uml::testing::RuntimeTestRoute runtime_route;
  require(jit_available() == 1);
  if (only == nullptr || std::strstr("cache_clear_moves_the_tails", only) != nullptr)
    cache_clear_moves_the_tails(0x1a32'0c01);
  if (only == nullptr ||
      std::strstr("side_exits_survive_a_cache_clear", only) != nullptr)
    side_exits_survive_a_cache_clear(0x1a32'0c11);
  std::puts("arm64-jit-a32-cache-reset: ok");
  return 0;
}
