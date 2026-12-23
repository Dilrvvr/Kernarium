// SPDX-License-Identifier: GPL-2.0-or-later

#include "aarch32_corpus_pack.hpp"

#include "cpu/arm64/aarch32/guest_key.hpp"
#include "cpu/arm64/jit/a32/a32_compiler.hpp"
#include "cpu/arm64/jit/jit_a32_frame.hpp"
#include "cpu/arm64/jit/jit_arena.hpp"
#include "cpu/arm64/jit/jit_cache_geometry.hpp"
#include "cpu/arm64/jit/jit_compile_arena.hpp"
#include "cpu/arm64/jit/jit_linking.hpp"
#include "cpu/arm64/jit/v2/v2_runtime.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <new>
#include <numeric>
#include <tuple>

namespace heap_count {
std::atomic<bool> counting{false};
std::atomic<std::size_t> allocations{0};
} // namespace heap_count

/* Counts the global allocations made while heap_count::counting is set, and
 * nothing else. */
void *operator new(std::size_t size) {
  if (heap_count::counting.load(std::memory_order_relaxed))
    heap_count::allocations.fetch_add(1, std::memory_order_relaxed);
  if (void *pointer = std::malloc(size == 0 ? 1 : size))
    return pointer;
  throw std::bad_alloc{};
}

void operator delete(void *pointer) noexcept { std::free(pointer); }

namespace uml::cpu::arm64::jit::a32 {
/* The compiler's friend: marks a compiler as the loop probe the compile of a
 * loop makes of itself, to see what that nested compile counts. */
struct A32CompilerProbeAccess final {
  static void make_probe(A32Compiler &compiler) noexcept { compiler.probing_ = true; }
  [[nodiscard]] static bool looping(const A32Compiler &compiler) noexcept {
    return compiler.looping_;
  }
  /* One instruction's slow edge, which also is the fault's, with two
   * translation paths, the first of which leaves the edge's label unbound:
   * the finished words, none where a label stayed unbound. */
  [[nodiscard]] static std::size_t two_paths_on_one_edge(A32Compiler &compiler) {
    compiler.block_.emplace_back(0xe591'0000U, 0x1000U, aarch32::ItState{},
                                 compiler.profile_, false);
    compiler.load_kept_gprs();
    const auto slow = compiler.cold_exit(A32Compiler::ColdPath::Kind::slow);
    uml::testing::require(compiler.shares_cold_path(compiler.cold_.back()),
                          "the edge is one a shared site takes over");
    auto &emitter = compiler.emitter_;
    const auto done = emitter.make_label();
    const std::array<Arm64Emitter::Label, 2> misses{emitter.make_label(),
                                                    emitter.make_label()};
    for (const auto miss : misses)
      emitter.branch(miss);
    emitter.bind(done);
    for (const auto miss : misses)
      compiler.translation_cold_.push_back(
          {.label = miss,
           .continuation = done,
           .fault = slow,
           .address = A32Compiler::address_register,
           .access = uml::memory::Access::read,
           .crossing = slow,
           .edge = 0});
    compiler.emit_cold_paths();
    return emitter.finish().size();
  }
};
} // namespace uml::cpu::arm64::jit::a32

namespace {

namespace arm64 = uml::cpu::arm64;
namespace aarch32 = arm64::aarch32;
using namespace arm64::jit::a32;
using namespace uml::testing::aarch32_corpus;
using uml::testing::require;

const void *direct_record(void *, std::uint64_t) {
  static const arm64::JitBlockLink record{};
  return &record;
}

const void *indirect_record(void *, std::uint64_t) {
  static const arm64::JitIndirectLink record{};
  return &record;
}

struct Sample {
  EmissionCounts counts;
  std::size_t words;
  std::size_t executable_words;
};

Sample compile(const Request &request, bool kept, bool head, bool traffic) {
  A32Compiler compiler{nullptr, kept ? direct_record : nullptr, false,
                      kept ? indirect_record : nullptr};
  compiler.count_prospective_head(head);
  compiler.count_link_transitions(traffic);
  const auto result = compiler.compile(request);
  return {compiler.counts(), result.translation.words.size(),
          result.translation.executable_words};
}

unsigned reason(const EmissionCounts &counts, SiteReason value) {
  return counts.sites[static_cast<unsigned>(value)];
}

struct Totals final {
  std::size_t cases{};
  std::size_t words{};
  std::size_t raw_mismatches{};
};

Sample compare(const Request &request, bool kept, bool head, Totals &totals) {
  const auto off = compile(request, kept, head, false);
  const auto on = compile(request, kept, head, true);
  require(off.counts.traffic_words == 0, "traffic is off");
  require(on.counts.traffic_words % 3 == 0, "three words per increment");
  require(on.executable_words == off.executable_words + on.counts.traffic_words,
          "executable words differ by exactly the traffic instructions");
  // Total words(on) = total words(off) + traffic words + the literal-pool
  // padding delta. A pool is aligned on its own, so an odd number of traffic
  // words can add or remove one padding word; each side's padding comes from
  // the emitter's own count, never from the totals.
  require(on.words + off.counts.pool_padding_words ==
              off.words + on.counts.pool_padding_words + on.counts.traffic_words,
          "total words account for both traffic and literal-pool padding");
  totals.raw_mismatches += on.words != off.words + on.counts.traffic_words;
  totals.words += off.words;
  ++totals.cases;
  require(off.counts.sites == on.counts.sites, "traffic preserves site counts");
  require(std::accumulate(on.counts.sites.begin(), on.counts.sites.end(), 0U) ==
              on.counts.memory_sites, "each emitted site has one reason");
  // A pending D shadow comes with a dirty vector, which the reason order
  // reports first, and the address register is the constant x8: neither
  // reason can occur, whatever the translation.
  require(reason(on.counts, SiteReason::pending_shadow) == 0 &&
              reason(on.counts, SiteReason::address) == 0,
          "pending shadow and address are zero by construction");
  require(on.counts.dirty_vector_shadowed <=
              reason(on.counts, SiteReason::dirty_vector),
          "a shadowed site is a dirty-vector site");
  return on;
}

Sample fixture(std::initializer_list<std::uint32_t> words, bool kept = true,
               bool head = true, std::uint32_t pc = 0x1000) {
  Totals totals;
  const auto result =
      compare({.key = aarch32::a32_key(pc),
               .bytes = std::as_bytes(std::span{words.begin(), words.size()})},
              kept, head, totals);
  require(result.words > 0, "fixture compiles");
  return result;
}

/* The counts of the store-tracked compile, as the executor makes it. The
 * executor discards them: only the ordinary compile's reach the census. */
EmissionCounts tracked(std::initializer_list<std::uint32_t> words) {
  A32Compiler compiler{nullptr, nullptr, true, nullptr};
  compiler.count_prospective_head(true);
  const auto result = compiler.compile(
      {.key = aarch32::a32_key(0x1000),
       .bytes = std::as_bytes(std::span{words.begin(), words.size()})});
  require(result.translation.words.size() > 0, "tracked fixture compiles");
  return compiler.counts();
}

void eligibility_and_exits() {
  constexpr auto ldr = 0xe591'0000U;
  constexpr auto svc = 0xef00'0000U;
  // LDREX r0, [r1]; ADD r0, r0, #1; STREX r2, r0, [r1]: one fused run.
  constexpr auto ldrex = 0xe191'0f9fU;
  constexpr auto add = 0xe280'0001U;
  constexpr auto strex = 0xe181'2f90U;
  for (const auto &[kept, head, expected] : std::array{
           std::tuple{false, true, SiteReason::not_kept},
           std::tuple{true, false, SiteReason::no_head},
           std::tuple{true, true, SiteReason::eligible}}) {
    const auto counts = fixture({ldr, svc}, kept, head).counts;
    require(reason(counts, expected) == 1, "site uses first failing reason");
    require(std::accumulate(counts.sites.begin(), counts.sites.end(), 0U) == 1,
            "one site, one reason");
    require(counts.kept_entry == kept, "kept entry follows emitted prologue");
    require(counts.fold_sites == 1 && counts.crossing_tests == 1,
            "word LDR folds and tests for crossing");
    require(counts.all_convert == (expected == SiteReason::eligible) &&
                counts.last_refill_read == 0 && counts.last_slow == 0,
            "a tail is there only for the sites that do not convert");
  }
  const auto exclusive = fixture({0xe1b0'2f9fU, 0xf57f'f01fU, svc}).counts;
  require(reason(exclusive, SiteReason::other_slow) == 1,
          "the fused LDREXD/CLREX uses a separate exclusive slow edge");
  // The alignment branch goes to that slow edge, which the fault edge made
  // after it does not displace as the latest.
  require(exclusive.memory_sites == 1 && exclusive.needs_s == 1,
          "the doubleword's alignment branch needs the slow edge");
  // The fused run shares one slow edge between its store and load sites, and
  // each site is counted with its alignment branch.
  const auto fused = fixture({ldrex, add, strex, svc}).counts;
  require(fused.memory_sites == 2 && reason(fused, SiteReason::other_slow) == 2 &&
              fused.needs_s == 2,
          "both sites of a fused run reach the shared slow edge with a branch");
  // The same run in the store-tracked compile holds its registers in a
  // window of scratch hosts; the window outranks that compile's not-kept.
  const auto windowed = tracked({ldrex, add, strex, svc});
  require(windowed.memory_sites == 2 &&
              reason(windowed, SiteReason::scratch_window) == 2 &&
              reason(windowed, SiteReason::not_kept) == 0,
          "a fused run in a scratch window reports the window");
  const auto untracked_window = fixture({ldrex, add, strex, svc}, false).counts;
  require(reason(untracked_window, SiteReason::not_kept) == 2 &&
              reason(untracked_window, SiteReason::scratch_window) == 0,
          "an unlinked compile opens no window");
  const auto vector = fixture({0xf422'070fU, svc}).counts; // vld1.8 {d0}, [r2]
  require(vector.needs_s == 1 && vector.crossing_paths == 1 &&
              vector.crossing_tests == 1,
          "a crossing path needs its own direct slow edge");
  const auto dirty = fixture({0xeeb7'0b00U, ldr, svc}).counts;
  require(reason(dirty, SiteReason::dirty_vector) == 1, "dirty vector at slow edge");
  // VADD.F64 D1, D0, D0 can hold D1 in a shadow, but the write also
  // dirties its Q slot, which is the earlier exclusion.
  const auto shadow = fixture({0xee30'1b00U, ldr, svc}).counts;
  require(reason(shadow, SiteReason::dirty_vector) == 1 &&
              shadow.dirty_vector_shadowed == 1,
          "a shadowed D write also marks its vector dirty");
  require(dirty.dirty_vector_shadowed == 0,
          "a dirty vector without a shadow is not counted as shadowed");
  const auto direct = fixture({0xea00'0000U}).counts; // b pc+8
  require(direct.exits.direct_with_record == 1 &&
              direct.exits.indirect_with_record == 0 &&
              direct.exits.direct_without_record == 0 &&
              direct.exits.indirect_without_record == 0 &&
              direct.exits.first_fallbacks == 0 && direct.bulk_tail == 0 &&
              direct.traffic_words == 3,
          "a direct exit has a record, and no fallback or tail of its own");
  const auto indirect = fixture({0xe12f'ff1eU}).counts; // bx lr
  require(indirect.exits.indirect_with_record == 1 &&
              indirect.exits.direct_with_record == 0 &&
              indirect.exits.direct_without_record == 0 &&
              indirect.exits.indirect_without_record == 0 &&
              indirect.exits.first_fallbacks == 0 &&
              indirect.traffic_words == 3,
          "indirect dispatch emits one link increment and no direct exit");
  // A direct exit gains a relocation for its constant target when converted;
  // an indirect exit holds its link record as a relocation already.
  require(direct.relocation_bucket == 2 && indirect.relocation_bucket == 1,
          "only a direct exit with a record adds a prospective relocation");
  require(fixture({0xea00'0000U}, false).counts.exits.direct_without_record == 1,
          "a linkless branch has no record");
  require(fixture({0xe12f'ff1eU}, false).counts.exits.indirect_without_record == 1,
          "a linkless indirect branch has no record");
  require(fixture({0xe320'f000U}, true, true, 0x1002).counts.noncanonical_targets == 1,
          "a branch emitted from a misaligned compile key is noncanonical");
#if UML_JIT_MEASUREMENT
  require(fixture({ldr, svc}).counts.traffic_words == 6 + 3,
          "hot site adds six words and refill adds three");
  require(vector.traffic_words == 6 + 3,
          "a shared site leaves the crossing, and its probes, to the routine");
#else
  require(fixture({ldr, svc}).counts.traffic_words == 0 && vector.traffic_words == 0,
          "the product compiler emits no A32 memory traffic increments");
#endif
}

/* The loop probe is a nested compile whose translation is thrown away: a
 * backward branch in it is no exit of the block, and the probe's counts stay
 * zero (the executor reads only the compile it installs). */
void the_loop_probe_counts_no_exits() {
  // ADD r0, r0, #1; B back to the ADD.
  const std::array<std::uint32_t, 2> words{0xe280'0001U, 0xeaff'fffdU};
  const Request request{.key = aarch32::a32_key(0x1000),
                        .bytes = std::as_bytes(std::span{words})};
  A32Compiler probe{nullptr, nullptr, false, nullptr};
  A32CompilerProbeAccess::make_probe(probe);
  require(probe.compile(request).translation.words.size() > 0,
          "the probe compiles the loop too");
  const auto &exits = probe.counts().exits;
  require(exits.direct_with_record == 0 && exits.direct_without_record == 0 &&
              exits.indirect_with_record == 0 &&
              exits.indirect_without_record == 0 &&
              exits.first_fallbacks == 0 && exits.traffic_words == 0 &&
              probe.counts().relocation_bucket == 0,
          "the loop probe counts no exit");
}

struct Shape final {
  std::size_t instructions{};
  std::size_t units{};
  bool loop{};
};

/* The linked translation of `code`, as the executor makes it. */
template <typename Unit, std::size_t N>
Shape shape(std::uint64_t key, const std::array<Unit, N> &code,
            std::size_t fetched = N * sizeof(Unit)) {
  A32Compiler compiler{nullptr, direct_record, false, indirect_record};
  const auto result = compiler.compile(
      {.key = key, .bytes = std::as_bytes(std::span{code}).first(fetched)});
  return {result.translation.guest_instructions, result.guest_units,
          A32CompilerProbeAccess::looping(compiler)};
}

void require_shape(Shape actual, std::size_t instructions, std::size_t units,
                   bool loop, const char *what) {
  require(actual.instructions == instructions && actual.units == units &&
              actual.loop == loop,
          what);
}

/* Where a block ends, what it consumed and whether it is a host loop. */
void block_shapes() {
  using aarch32::a32_key;
  using aarch32::t32_key;
  // ADD r0, r1, r2 (each #1); SVC.
  constexpr std::array<std::uint32_t, 4> adds{0xe280'0001U, 0xe281'1001U,
                                              0xe282'2001U, 0xef00'0000U};
  require_shape(shape(a32_key(0x1000), adds), 4, 4, false, "a straight block");
  require_shape(shape(a32_key(0xffff'fff8U), adds), 4, 4, false,
                "a block whose PC wraps");
  require_shape(shape(a32_key(0x1000), adds, 8), 2, 2, false,
                "the fetch window cuts the block");
  // ADDS; ADD.W; ADDS; MOVW; SVC: halfwords and words.
  constexpr std::array<std::uint16_t, 7> mixed{0x3001, 0xf101, 0x0101, 0x3201,
                                               0xf240, 0x0300, 0xdf00};
  require_shape(shape(t32_key(0x1000), mixed), 5, 7, false,
                "a T32 block of both widths");
  // The ADD.W starts two bytes before the wrap; its second halfword is at zero.
  require_shape(shape(t32_key(0xffff'fffcU), mixed), 5, 7, false,
                "a T32 block whose PC wraps inside an instruction");
  require_shape(shape(t32_key(0x1000), mixed, 4), 1, 1, false,
                "the fetch window ends inside a T32 instruction");
  // ITTE EQ; ADDEQ; ADDEQ; ADDNE; SVC.
  constexpr std::array<std::uint16_t, 5> it_block{0xbf06, 0x1c40, 0x1c49,
                                                  0x1c52, 0xdf00};
  require_shape(shape(t32_key(0x1000), it_block), 5, 5, false, "an IT block");
  require_shape(shape(t32_key(0x1000), it_block, 4), 2, 2, false,
                "the fetch window ends inside an IT block");
  // 59 ADDS, then ITTTE with its four moves, then SVC: the IT block opened by
  // the sixtieth instruction carries the block past the T32 limit, and it ends
  // with that block, not before.
  std::array<std::uint16_t, 65> past_limit{};
  past_limit.fill(0x3001);
  const std::array<std::uint16_t, 6> tail{0xbf03, 0x2001, 0x2102,
                                          0x2203, 0x2304, 0xdf00};
  std::copy(tail.begin(), tail.end(), past_limit.begin() + 59);
  require_shape(shape(t32_key(0x1000), past_limit), 64, 64, false,
                "an IT block that runs past the T32 limit");
  // ADD; ADD; LDREX r2, [r1]; ADD; STREX r3, r2, [r1]; SVC: the exclusive
  // opens a block of its own, so the block before it consumes two.
  constexpr std::array<std::uint32_t, 6> split{
      0xe280'0001U, 0xe281'1001U, 0xe191'2f9fU,
      0xe282'2001U, 0xe181'3f92U, 0xef00'0000U};
  require_shape(shape(a32_key(0x1000), split), 2, 2, false,
                "a block split before an exclusive");
  // ADDS; LDREX r2, [r1].
  constexpr std::array<std::uint16_t, 3> t32_split{0x3001, 0xe851, 0x2f00};
  require_shape(shape(t32_key(0x1000), t32_split), 1, 1, false,
                "a T32 block split before an exclusive");
  // CMP r0, #0; BEQ over the ADD; ADD; SVC, and a CBZ: side exits.
  constexpr std::array<std::uint32_t, 4> forward{0xe350'0000U, 0x0a00'0000U,
                                                 0xe281'1001U, 0xef00'0000U};
  require_shape(shape(a32_key(0x1000), forward), 4, 4, false,
                "a forward side exit");
  constexpr std::array<std::uint16_t, 3> compare_branch{0xb100, 0x3101, 0xdf00};
  require_shape(shape(t32_key(0x1000), compare_branch), 3, 3, false,
                "a CBZ side exit");
  // ADD; ADD; BNE back to the second ADD; SVC: a side exit that loops nowhere.
  constexpr std::array<std::uint32_t, 4> inner{0xe280'0001U, 0xe281'1001U,
                                               0x1aff'fffdU, 0xef00'0000U};
  require_shape(shape(a32_key(0x1000), inner), 4, 4, false,
                "a backward side exit");
  // SUBS r0, #1; BNE to the SUBS, in A32 and T32: host loops.
  constexpr std::array<std::uint32_t, 2> counted{0xe250'0001U, 0x1aff'fffdU};
  require_shape(shape(a32_key(0x1000), counted), 2, 2, true, "a counted loop");
  constexpr std::array<std::uint16_t, 2> t32_counted{0x3801, 0xd1fd};
  require_shape(shape(t32_key(0x1000), t32_counted), 2, 2, true,
                "a T32 counted loop");
  // ADD; ADD; B back to the second ADD: the tail goes elsewhere.
  constexpr std::array<std::uint32_t, 3> elsewhere{0xe280'0001U, 0xe281'1001U,
                                                   0xeaff'fffdU};
  require_shape(shape(a32_key(0x1000), elsewhere), 3, 3, false,
                "a backward branch past the start");
  // LDREX; ADD; STREX; SUBS; BNE to the LDREX: a loop with an exclusive is
  // not a host loop.
  constexpr std::array<std::uint32_t, 5> exclusive_loop{
      0xe191'2f9fU, 0xe282'2001U, 0xe181'3f92U, 0xe250'0001U, 0x1aff'fffaU};
  require_shape(shape(a32_key(0x1000), exclusive_loop), 5, 5, false,
                "a loop with an exclusive");
}

void pool_padding() {
  constexpr auto nop = 0xd503'201fU;
  arm64::Arm64Emitter odd;
  odd.load_literal_constant(0, 0x1234);
  require(odd.finish().size() == 4 && odd.pool_padding_words() == 1,
          "an odd executable prefix pads the literal pool");
  arm64::Arm64Emitter even;
  even.load_literal_constant(0, 0x1234);
  even.emit(nop);
  require(even.finish().size() == 4 && even.pool_padding_words() == 0,
          "an even executable prefix needs no padding");
  arm64::Arm64Emitter no_pool;
  no_pool.emit(nop);
  require(no_pool.finish().size() == 1 && no_pool.pool_padding_words() == 0,
          "no pool needs no padding");
}

void placement_padding() {
  constexpr std::array<std::uint32_t, 1> words{0xd503'201fU};
  arm64::jit::detail::ExecutableArena arena{16U * 1024U};
  arm64::JitBlockLinkTable links{4};
  arm64::JitBlockLink empty{.guest_pc = 1};
  const auto first = arena.store_block(0x1000, words, {}, {}, links, empty);
  const auto second = arena.store_block(0x1004, words, {}, {}, links, empty);
  require(first && second && first.placement_padding_bytes == 0 &&
              second.placement_padding_bytes == 12,
          "the second block skips from one word to a 16-byte boundary");
}

/* A translation with kept registers calls the cold routine by one BL, which
 * the store aims at the copy that the block's slab of the arena holds: the
 * first such block of a slab brings the copy, the next one finds it, and an
 * arena that was emptied writes it again. */
void cold_calls_reach_the_slabs_copy() {
  namespace detail = arm64::jit::detail;
  constexpr std::array<std::uint32_t, 2> code{0xe591'0000U,  // ldr r0, [r1]
                                              0xef00'0000U}; // svc #0
  A32Compiler compiler{nullptr, direct_record, false, indirect_record};
  const auto translation = compiler
                               .compile({.key = aarch32::a32_key(0x1000),
                                         .bytes = std::as_bytes(std::span{code})})
                               .translation;
  std::vector<std::size_t> calls;
  for (const auto &relocation : translation.relocations)
    if (relocation.kind == arm64::JitRelocationKind::cold_routine)
      calls.push_back(relocation.word);
  require(!calls.empty(), "a load has a site that calls the routine");
  const auto routine = arm64::jit::a32_cold_routine();
  arm64::JitBlockLinkTable links{64};
  arm64::JitBlockLink empty{.guest_pc = 1};
  const auto store = [&](detail::ExecutableArena &arena) {
    return arena.store_block(0x1000, translation.words,
                             translation.relocations, {}, links, empty);
  };
  /* The copy that every call of a stored block reaches. */
  const auto copy_of = [&](const detail::ExecutableArena::StoredBlock &stored) {
    require(static_cast<bool>(stored), "the block is stored");
    const auto *words = static_cast<const std::uint32_t *>(stored.code);
    const std::uint32_t *copy = nullptr;
    for (const auto call : calls) {
      require((words[call] & 0xfc00'0000U) == 0x9400'0000U, "a BL");
      const auto *target = words + call +
                           (static_cast<std::int32_t>(words[call] << 6) >> 6);
      require(copy == nullptr || copy == target, "every call reaches one copy");
      copy = target;
    }
    require(std::equal(routine.begin(), routine.end(), copy),
            "the copy holds the routine with its literals");
    return copy;
  };

  detail::ExecutableArena bare{64U * 1024U};
  bare.enable_slabs(arm64::jit::v2::thunk_words(), 64U * 1024U);
  require(!store(bare), "an arena without the routine refuses the block");

  detail::ExecutableArena small{routine.size_bytes() + 64U};
  small.enable_slabs({}, 64U * 1024U, routine);
  require(!store(small), "no room for the routine and the block");

  constexpr std::size_t slab = 32U * 1024U;
  detail::ExecutableArena arena{2U * slab};
  arena.enable_slabs(arm64::jit::v2::thunk_words(), slab, routine);
  const auto first = store(arena);
  const auto *copy = copy_of(first);
  const auto second = store(arena);
  require(copy_of(second) == copy, "the slab holds one copy");
  const auto *base = static_cast<const std::uint32_t *>(arena.base());
  require(copy < static_cast<const std::uint32_t *>(first.code),
          "the copy is in front of the first block that calls it");
  /* A block that the second slab takes calls a copy there. */
  const std::vector<std::uint32_t> filler(slab / 8U, 0xd503'201fU);
  while (arena.placement(translation.words.size_bytes()).code <
         reinterpret_cast<const std::byte *>(base) + slab)
    require(arena.store(filler) != nullptr, "the filler fits");
  const auto *other = copy_of(store(arena));
  require(other >= base + slab / 4U, "the second slab has its own copy");
  arena.reset();
  const auto again = store(arena);
  require(copy_of(again) == copy, "an emptied arena writes the copy again");
}

/* A second translation path on an edge that a shared site took over without
 * binding the edge's label: the edge gets a path of its own. */
void a_second_path_on_a_shared_edge() {
  A32Compiler compiler{nullptr, direct_record, false, indirect_record};
  require(A32CompilerProbeAccess::two_paths_on_one_edge(compiler) != 0,
          "every label of the two paths is bound");
}

/* The heap allocations that building a compiler and compiling one block make
 * with the given compile arena. */
std::size_t compile_allocations(arm64::jit::CompileArena &arena,
                                std::span<const std::uint32_t> code,
                                std::size_t &words) {
  arena.reset();
  const Request request{.key = aarch32::a32_key(0x1000),
                        .bytes = std::as_bytes(code)};
  heap_count::allocations = 0;
  heap_count::counting = true;
  {
    A32Compiler compiler{nullptr, direct_record, false, indirect_record,
                         &arena};
    words = compiler.compile(request).translation.words.size();
  }
  heap_count::counting = false;
  return heap_count::allocations;
}

/* An ordinary linked block of a product executor compiles in the v2 compile
 * arena, which holds the whole compilation. A cold-path record that grows
 * pushes the lists past the arena, and the block then allocates. */
void ordinary_block_in_the_product_arena() {
  std::array<std::uint32_t, 33> code;
  code.fill(0xe591'0000U); // ldr r0, [r1]
  code[31] = 0xe320'f000U; // nop
  code[32] = 0xef00'0000U; // svc #0
  arm64::jit::CompileArena product{arm64::jit_v2_compile_arena_bytes()};
  arm64::jit::CompileArena roomy{4U * 1024U * 1024U};
  std::size_t product_words = 0, roomy_words = 0;
  // The first compile builds the decoder's static tables on the heap.
  (void)compile_allocations(roomy, code, roomy_words);
  const auto in_roomy = compile_allocations(roomy, code, roomy_words);
  const auto in_product = compile_allocations(product, code, product_words);
  std::printf("A32 ordinary block: %zu words, %zu heap allocations in the "
              "product arena of %zu bytes\n",
              product_words, in_product, product.capacity());
  require(product_words == roomy_words && product_words == 428,
          "the arena changes no word of the block");
  require(in_roomy == 0, "a roomy arena holds the whole compilation");
  require(in_product == 0, "the product arena holds an ordinary block");
}

/* A memory site with a changed vector register calls the shared cold routine:
 * the translation keeps no slow path of its own for it. */
void dirty_vector_site_shares_the_cold_path() {
  const std::array<std::uint32_t, 3> code{
      0xf220'0840U,  // vadd.i32 q0, q0, q0
      0xe591'4000U,  // ldr r4, [r1]
      0xef00'0000U}; // svc #0
  A32Compiler compiler{nullptr, direct_record, false, indirect_record};
  const auto result = compiler.compile(
      {.key = aarch32::a32_key(0x1000), .bytes = std::as_bytes(std::span{code})});
  require(reason(compiler.counts(), SiteReason::dirty_vector) == 1,
          "the site has a changed vector register");
  // cold_words: TLB, crossing, float, then one slot per kind of cold path,
  // of which the second is the slow helper's.
  require(result.translation.cold_words[4] == 0,
          "the edge has no slow path of its own");
}

} // namespace

int main(int argc, char **argv) {
  require(argc == 2, "expected AArch32 corpus path");
  ordinary_block_in_the_product_arena();
  cold_calls_reach_the_slabs_copy();
  a_second_path_on_a_shared_edge();
  dirty_vector_site_shares_the_cold_path();
  eligibility_and_exits();
  the_loop_probe_counts_no_exits();
  block_shapes();
  pool_padding();
  placement_padding();
  const auto pack = read_pack(read_file(argv[1]));
  Totals base, linked;
  const auto compile_case = [&](const Request &request) {
    compare(request, false, false, base);
    compare(request, true, true, linked);
  };
  for (const auto &record : pack.records) {
    if ((record.profiles & kProfileBit) == 0)
      continue;
    for (const auto &test : record.cases) {
      const auto pc = kCodeBase + test.origin;
      const bool thumb = (test.flags & kFlagThumb) != 0;
      const Request request{
          .key = thumb ? aarch32::t32_key(pc) : aarch32::a32_key(pc),
          .bytes = std::as_bytes(std::span{test.halves})};
      compile_case(request);
    }
  }
  require(base.cases > 0, "the corpus was compiled");
  std::printf("A32 corpus compile: %zu cases, %zu words\n", base.cases, base.words);
  std::printf("A32 corpus traffic: raw total-word mismatches %zu unlinked, %zu linked\n",
              base.raw_mismatches, linked.raw_mismatches);
  const std::array<std::uint32_t, 1> words{0xea00'0000U};
  const Request request{.key = aarch32::a32_key(0x1000),
                        .bytes = std::as_bytes(std::span{words})};
  const auto off = compile(request, true, true, false);
  const auto on = compile(request, true, true, true);
  std::printf("A32 linked B: total words %zu -> %zu, padding %u -> %u, traffic %u\n",
              off.words, on.words, off.counts.pool_padding_words,
              on.counts.pool_padding_words, on.counts.traffic_words);
  std::puts("A32 emission counts passed");
}
