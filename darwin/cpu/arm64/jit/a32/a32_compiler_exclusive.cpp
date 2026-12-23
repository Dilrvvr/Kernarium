// SPDX-License-Identifier: GPL-2.0-or-later
//
// LL/SC fusion for the AArch32 exclusives (the A64 compiler's
// try_emit_native_exclusive_run): a LDREX{B,H,D}, up to four register-only
// data processing instructions and a STREX{B,H,D} on the same address at the
// start of a block become one host load-exclusive, the instructions, and one
// host store-exclusive (a load-exclusive pair for the doubleword), so the
// guest's monitor is the host's. The guest address is translated for write
// and for read before the monitor is established and the registers the run
// needs are resident, so only register instructions execute between the host
// pair; a failed store leaves the status register to the guest's retry loop,
// exactly as the architecture allows.
//
// A STREX under a condition (STREXEQ after a CMP, the compare-and-swap
// idiom) tests the host flags the run's CMP, or a flag-setting ADDS, SUBS,
// MOVS or logical operation, left, and a conditional branch (to code before or
// after the run) or CBZ/CBNZ between the two (the other compare-and-swap and
// try-lock idiom, LDREX, CMP, BNE out, STREX) tests them too. A DMB between
// the two (an acquire-release compare-and-swap) runs as a store-release and a
// barrier after the store: a barrier inside the host pair may end its
// monitor, and the two keep the barrier's order on both sides. An ADC, SBC or
// RSC reads the carry the run's own flag-setting instruction left, or the
// guest's, loaded before the monitor. When the branch is taken or the
// store's condition fails, the run is discarded as if it had not started: the
// exit publishes nothing and the LDREX that opens the block runs again
// semantically, so the guest's loop meets the architecture at every exit.
// Whatever the run declines (a pair that is not a doubleword, a condition on
// anything but the store, an instruction that is not plain register
// arithmetic, an IT block, too many live registers) takes the slow helper,
// one instruction at a time. The store-tracked variant of the block, which
// another vCPU's reservation calls for, fuses the same run: it binds the
// registers in a window of scratch hosts for the run and records the store's
// range once the host store has succeeded.

#include "a32_compiler.hpp"

#include "a32_encoders.hpp"
#include "a32_operations.hpp"

#include <array>
#include <bit>
#include <cstddef>

namespace uml::cpu::arm64::jit::a32 {

using aarch32::Status;
using ::uml::memory::Access;

namespace {

constexpr unsigned host_address = 21;
/* Instructions between the load and the store. */
constexpr std::size_t maximum_interval = 4;
/* The hosts that keep the old values of the registers a run overwrites before
 * its store, for the rollback of a run a predecessor may have linked to (the
 * run's own instructions use neither: x2 holds a predicated result and x16 a
 * register-shifted operand, and the run has none of them). */
constexpr std::size_t saved_register_count = 2;
constexpr std::array<unsigned, saved_register_count> saved_registers{2, 16};

[[nodiscard]] unsigned size_field(unsigned bytes) noexcept {
  return bytes == 1U ? 0U : bytes == 2U ? 1U : 2U;
}

} // namespace

std::size_t A32Compiler::try_fuse_exclusive() {
  /* The store-tracked variant of a block binds no registers, which the run
   * needs in hosts for its whole interval: it opens a window of scratch
   * hosts for the run alone. Whether a run fuses never depends on the
   * variant, or the variant would not be the block's. */
  const bool windowed = track_direct_stores_ && no_gprs_bound();
  if (count_ != 0U || single_ || block_.size() < 2U ||
      !(gprs_kept_across_links() || gpr_slots_unbound() || windowed))
    return 0;
  const auto &first = block_[0];
  if (first.it != 0U || first.inst.cond < 14U)
    return 0;
  if (first.inst.status != Status::ok)
    return 0;
  const auto load = describe_transfer(first.inst);
  if (load.kind != Transfer::Kind::exclusive || !load.load ||
      load.t == load.n || load.t == 15U || load.n == 15U)
    return 0;
  // A doubleword names two registers, distinct from each other and the base.
  const bool pair = load.bytes == 8U;
  if (pair && (load.t2 == load.t || load.t2 == load.n || load.t2 == 15U))
    return 0;

  // Find the store and check what lies between.
  std::size_t store_index = 0;
  Transfer store;
  bool compare_seen = false;
  bool flags_first = false;
  bool reads_old_flags = false;
  bool leaves = false;
  // A barrier between the load and the store (see the store's emission), and
  // the guest registers the run overwrites before the store.
  bool barrier_full = false;
  bool barrier_store = false;
  std::uint16_t written = static_cast<std::uint16_t>(
      1U << load.t | (pair ? 1U << load.t2 : 0U));
  for (std::size_t index = 1; index < block_.size() &&
                              index <= maximum_interval + 1U; ++index) {
    const auto &d = block_[index];
    const auto &inst = d.inst;
    if (d.it != 0U || inst.status != Status::ok)
      return 0;
    const auto info = op_info(inst.form);
    if (is_exclusive_op(info.op)) {
      store = describe_transfer(inst);
      if (store.load || store.bytes != load.bytes || store.n != load.n ||
          store.imm != load.imm || store.t == 15U || store.d == 15U)
        return 0;
      if (pair && (store.t2 == 15U || store.t2 == store.t ||
                   store.d == store.t || store.d == store.t2 ||
                   store.d == store.n))
        return 0;
      store_index = index;
      break;
    }
    // A register-only operation: no register-controlled shift, no carry
    // input, no PC, and the base is never rewritten.
    const auto &o = inst.operands;
    if (info.op == Op::dmb) {
      if (inst.cond < 14U)
        return 0;
      ((inst.word & 3U) == 2U ? barrier_store : barrier_full) = true;
      continue;
    }
    if (conditional_branch(inst)) {
      // The taken arm leaves the run: a B reads the flags, so a compare must
      // have set them in the run or they are loaded before it starts.
      leaves = true;
      if (info.op == Op::b && !compare_seen)
        flags_first = true;
      continue;
    }
    if (inst.cond < 14U)
      return 0;
    switch (info.op) {
    case Op::add: case Op::sub: case Op::and_: case Op::orr: case Op::eor:
    case Op::bic: case Op::orn: case Op::rsb: case Op::mov: case Op::mvn:
    case Op::cmp: case Op::cmn: case Op::adc: case Op::sbc: case Op::rsc:
      break;
    default:
      return 0;
    }
    const bool compare = info.op == Op::cmp || info.op == Op::cmn;
    if (info.shape != Shape::immediate && info.shape != Shape::reg)
      return 0;
    // A flag-setting operation sets the host flags as the guest's, which the
    // run leaves for what follows: the store's condition and the branches of
    // the run read them there. A logical one keeps V and, with no shift, C,
    // and an ADC, SBC or RSC consumes C, so each reads the flags it finds:
    // they are loaded before the monitor, not inside it.
    const bool sets_flags = !compare && o.setflags;
    const bool carry_input =
        info.op == Op::adc || info.op == Op::sbc || info.op == Op::rsc;
    if ((sets_flags && info.op != Op::add && info.op != Op::sub &&
         info.op != Op::rsb && !carry_input) ||
        (carry_input && !compare_seen))
      reads_old_flags = true;
    compare_seen = compare_seen || compare || sets_flags;
    if (info.shape == Shape::reg && o.shift_t == aarch32::SRType::RRX)
      return 0;
    const unsigned n = info.sp_base ? 13U : static_cast<unsigned>(o.n);
    const bool moves = info.op == Op::mov || info.op == Op::mvn;
    if ((!moves && n == 15U) || (info.shape == Shape::reg && o.m == 15))
      return 0;
    if (!compare && (o.d == 15 || static_cast<unsigned>(o.d) == load.n))
      return 0;
    if (!compare)
      written = static_cast<std::uint16_t>(written | 1U << o.d);
  }
  if (store_index == 0U)
    return 0;
  const bool conditional = block_[store_index].inst.cond < 14U;

  // The registers the run keeps resident: all of them or none.
  std::array<bool, 16> needed{};
  std::size_t needed_count = 0;
  const auto need = [&](unsigned guest) {
    if (!needed[guest]) {
      needed[guest] = true;
      ++needed_count;
    }
  };
  need(load.n);
  need(load.t);
  need(store.t);
  need(store.d);
  if (pair) {
    need(load.t2);
    need(store.t2);
  }
  for (std::size_t index = 1; index < store_index; ++index) {
    const auto &inst = block_[index].inst;
    const auto info = op_info(inst.form);
    const auto &o = inst.operands;
    if (info.op == Op::dmb)
      continue;
    if (conditional_branch(inst)) {
      if (info.op != Op::b)
        need(static_cast<unsigned>(o.n));
      continue;
    }
    const bool compare = info.op == Op::cmp || info.op == Op::cmn;
    const bool moves = info.op == Op::mov || info.op == Op::mvn;
    if (!moves)
      need(info.sp_base ? 13U : static_cast<unsigned>(o.n));
    if (info.shape == Shape::reg)
      need(static_cast<unsigned>(o.m));
    if (!compare)
      need(static_cast<unsigned>(o.d));
  }
  if (needed_count > scratch_window_size)
    return 0;

  const unsigned bytes = load.bytes;
  const auto slow = cold_exit(ColdPath::Kind::exclusive_slow);
  const auto fault = cold_exit(ColdPath::Kind::memory_fault);
  /*
   * The exit that discards the run. Its flags are the memory state of this
   * point, before load_flags() below. A run a predecessor may link to has its
   * registers in their hosts, so the exit puts back the (at most two) the run
   * overwrote before the store, from copies taken before the load, and
   * publishes all fifteen. A run that overwrites more is entered only from the
   * executor, which loads every core register from CpuState: the run writes no
   * CpuState slot before an exit, so the exit publishes nothing, whatever the
   * kept-register hosts hold, and such a block is no link target. A run with
   * no exit has no state to put back and may be linked to.
   */
  const bool exits = leaves || conditional;
  const auto written_count = static_cast<std::size_t>(std::popcount(written));
  const bool linkable = gprs_kept_across_links() &&
                        (!exits || written_count <= saved_register_count);
  Arm64Emitter::Label rollback{};
  std::size_t rollback_index = 0;
  if (exits) {
    rollback = cold_exit(ColdPath::Kind::exclusive_rollback);
    rollback_index = cold_.size() - 1U;
    if (!linkable) {
      cold_[rollback_index].dirty_gprs = 0;
      cold_[rollback_index].dirty_vectors = 0;
    }
  }

  if (windowed)
    begin_scratch_gpr_window();
  const unsigned base = use(load.n, fallback_n);
  const auto form_address = [&] {
    if (load.imm != 0U)
      emit(enc::add_i(address_register, base, load.imm));
    else
      emit(enc::mov(address_register, base));
  };
  form_address();
  emit_alignment_check(address_register, bytes, slow);
  emit_translate(address_register, Access::write, slow, slow, bytes,
                 std::nullopt, static_cast<unsigned>(bytes));
  emit(enc::x::mov(host_address, address_register));
  form_address();
  emit_translate(address_register, Access::read, slow, fault, bytes);
  emit(enc::x::cmp(address_register, host_address));
  emitter_.branch_condition(slow, enc::ne);

  // A conditional store or a branch reads the host flags: make them valid
  // before the monitor is established unless the run's own compare sets them.
  // The address check above sets the host flags, so this follows it.
  if (flags_first || reads_old_flags || (conditional && !compare_seen))
    load_flags();

  // Bind everything the interval reads before it starts.
  const auto preload = [&](unsigned guest) {
    (void)read_native_gpr(guest, false, fallback_m);
  };
  for (std::size_t index = 1; index < store_index; ++index) {
    const auto &inst = block_[index].inst;
    const auto info = op_info(inst.form);
    const auto &o = inst.operands;
    if (info.op == Op::dmb)
      continue;
    if (conditional_branch(inst)) {
      if (info.op != Op::b)
        preload(static_cast<unsigned>(o.n));
      continue;
    }
    const bool moves = info.op == Op::mov || info.op == Op::mvn;
    if (!moves)
      preload(info.sp_base ? 13U : static_cast<unsigned>(o.n));
    if (info.shape == Shape::reg)
      preload(static_cast<unsigned>(o.m));
  }
  const auto is_loaded = [&](unsigned guest) {
    return guest == load.t || (pair && guest == load.t2);
  };
  if (!is_loaded(store.t))
    preload(store.t);
  if (pair && !is_loaded(store.t2))
    preload(store.t2);
  if (exits && linkable) {
    auto &cold = cold_[rollback_index];
    std::size_t saved = 0;
    for (unsigned guest = 0; guest < 15U; ++guest) {
      if ((written & (1U << guest)) == 0U)
        continue;
      const auto host = use(guest, fallback_n);
      emit(enc::mov(saved_registers[saved], host));
      cold.restore_host[saved] = static_cast<std::uint8_t>(host);
      cold.restore_from[saved] = static_cast<std::uint8_t>(saved_registers[saved]);
      ++saved;
    }
    cold.restores = static_cast<std::uint8_t>(saved);
  }
  // A store that may be skipped, or a run that may be left before it,
  // keeps the status register's old value.
  const auto status =
      write_native_gpr(store.d, false, conditional || leaves, fallback_n);
  const auto loaded = write_native_gpr(load.t, false, false, fallback_n);
  const auto loaded_high =
      pair ? write_native_gpr(load.t2, false, false, fallback_n) : loaded;
  // The interval: the host load, the instructions, the host store.
  if (pair)
    emit(enc::ldxp_w(loaded.host, loaded_high.host, host_address,
                     load.acquire));
  else
    emit(enc::ldxr(size_field(bytes), loaded.host, host_address,
                   load.acquire));
  commit_native_gpr(loaded, load.t, false);
  if (pair)
    commit_native_gpr(loaded_high, load.t2, false);
  link_target_safe_ = linkable;
  count_ = 1;
  for (; count_ < store_index; ++count_) {
    const auto info = op_info(cur().inst.form);
    if (info.op == Op::dmb)
      continue;
    if (conditional_branch(cur().inst))
      emit_run_exit_branch(rollback);
    else
      (void)emit_operation(info);
  }
  if (conditional)
    emitter_.branch_condition(rollback, block_[store_index].inst.cond ^ 1U);
  mark_direct_memory_write();
  const auto source = read_native_gpr(store.t, false, fallback_m);
  /* A barrier between the load and the store orders what comes before it
   * ahead of the store and of everything after. The host pair holds none (a
   * barrier inside it may end the monitor): the store is a store-release,
   * which orders what comes before it, and the barrier follows it, which
   * orders the store and what comes after as the guest's did. */
  const bool release = store.release || barrier_full || barrier_store;
  if (pair) {
    const auto source_high = read_native_gpr(store.t2, false, fallback_m);
    emit(enc::stxp_w(status.host, source.host, source_high.host, host_address,
                     release));
  } else {
    emit(enc::stxr(size_field(bytes), status.host, source.host, host_address,
                   release));
  }
  if (barrier_full)
    emit(enc::dmb_ish());
  else if (barrier_store)
    emit(enc::dmb_ishst());
  commit_native_gpr(status, store.d, false);
  if (track_direct_stores_) {
    // The store's range is recorded at the store's own index (count_), and
    // only for a store that happened: a failed one wrote nothing.
    const auto failed = make_label();
    compare_zero(failed, status.host, false, true);
    track_direct_store(host_address, bytes);
    bind(failed);
  }
  clear_exclusive_monitor();
  emitter_.load_b(host_address, 19, offsetof(JitChainState, link_selector));
  if (windowed)
    end_scratch_gpr_window();
  // The caller's loop counts the last instruction of the run.
  return store_index + 1U;
}

/*
 * LDREXD (or LDAEXD) with a CLREX straight after it, the AArch32 idiom for an
 * atomic 64-bit load: the load opens a monitor that the CLREX ends at once,
 * so the pair leaves the registers loaded and no monitor behind. It is one
 * single-copy-atomic host load (an acquire load for LDAEXD), and the CLREX,
 * which follows in the block, ends the monitor and the block as it always
 * does. Nothing is opened, so no software reservation is registered for the
 * other vCPUs to track. A fault, an alignment fault included, takes the slow
 * helper, which raises it exactly as the single instruction does: the
 * address is checked and translated before any register is written.
 */
bool A32Compiler::try_atomic_pair_load(const Transfer &load) {
  if (count_ != 0U || single_ || count_ + 1U >= block_.size())
    return false;
  const auto &first = cur();
  const auto &next = block_[count_ + 1U];
  if (first.it != 0U || first.inst.status != Status::ok ||
      first.inst.cond < 14U || next.it != 0U ||
      next.inst.status != Status::ok || next.inst.cond < 14U ||
      op_info(next.inst.form).op != Op::clrex)
    return false;
  if (load.kind != Transfer::Kind::exclusive || !load.load || load.bytes != 8U ||
      load.t == load.t2 || load.t == 15U || load.t2 == 15U || load.n == 15U)
    return false;
  const auto slow = cold_exit(ColdPath::Kind::exclusive_slow);
  const auto fault = cold_exit(ColdPath::Kind::memory_fault);
  form_address(load);
  emit_alignment_check(address_register, 8, slow);
  emit_translate(address_register, Access::read, slow, fault, 8);
  emit(load.acquire ? enc::ldar(3, fallback_m, address_register)
                    : enc::ldr_x(fallback_m, address_register, 0));
  const auto low = def(load.t, false, fallback_n);
  emit(enc::mov(low.native.host, fallback_m));
  done(low);
  const auto high = def(load.t2, false, fallback_n);
  emit(enc::x::lsr_i(high.native.host, fallback_m, 32));
  done(high);
  return true;
}

} // namespace uml::cpu::arm64::jit::a32
