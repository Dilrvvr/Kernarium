// SPDX-License-Identifier: GPL-2.0-or-later
//
// VFP and Advanced SIMD: the register views and the floating-point
// environment, and the dispatch to the families.
//
// Q0-Q15 are CpuState vectors 0-15, which the A64 compiler's vector
// residency binds to host registers V16-V31: a Q operand is its resident
// host register. D n is the low (even n) or high (odd n) 64 bits of Q n/2 and
// S n is the 32-bit lane n%4 of Q n/4, so an operand narrower than a Q is
// read by moving its lane into a scratch register and written by inserting
// the result into the lane: a scalar or 64-bit A64 operation zeroes the rest
// of its destination, which here is another register or lane.
//
// Floating point. A VFP instruction runs under the guest's FPCR, which the
// executor installs in the host before the first block (the native floating
// point environment), and an Advanced SIMD floating-point instruction under
// the Standard FPSCR value: FZ and DN set, round to nearest, AHP and FZ16 the
// guest's. The host FPCR keeps the mode it has across exits and links, as the
// gadget engine's does: CpuState::a32_fp_standard records it, a translation
// switches only where the instruction needs the other mode, and tests the
// byte at the first such instruction (set_fp_mode). fp_mode_ is what the
// translation knows of the host at the point being translated.

#include "a32_compiler.hpp"

#include "a32_encoders.hpp"
#include "a32_operations.hpp"
#include "a32_vector_encoders.hpp"

namespace uml::cpu::arm64::jit::a32 {

namespace {

constexpr std::uint32_t fpcr_standard_bits = 0x0300'0000U; // DN and FZ
constexpr std::uint32_t fpcr_guest_kept_bits = 0x0408'0000U; // AHP and FZ16

} // namespace

// ---------------------------------------------------------------------------
// The register views.

JitCompilerFamilies::NativeVector A32Compiler::read_q(unsigned q,
                                                      unsigned fallback,
                                                      bool low_only) {
  ensure_q_slot(q);
  if (!low_only)
    for (std::size_t entry = 0; entry < d_shadows_.size(); ++entry)
      if (d_shadows_[entry].d == static_cast<int>(2U * q + 1U))
        write_back_d_shadow(entry);
  return read_native_vector(q, fallback);
}

JitCompilerFamilies::NativeVector A32Compiler::write_q(unsigned q,
                                                       bool reads_old,
                                                       unsigned fallback,
                                                       bool keeps_high) {
  ensure_q_slot(q);
  /* A write that reads the old register keeps the lanes it does not write,
   * which the shadow's are the current ones of. */
  if (!keeps_high)
    drop_d_shadow(2U * q + 1U, reads_old);
  return write_native_vector(q, reads_old, fallback);
}

unsigned A32Compiler::q_use(unsigned q, unsigned fallback) {
  return read_q(q, fallback).host;
}

JitCompilerFamilies::NativeVector A32Compiler::q_def(unsigned q,
                                                     bool reads_old,
                                                     unsigned fallback) {
  return write_q(q, reads_old, fallback);
}

void A32Compiler::q_done(NativeVector value, unsigned q) {
  commit_native_vector(value, q);
}

unsigned A32Compiler::d_use(unsigned d, unsigned scratch) {
  if ((d & 1U) == 0U)
    return read_q(d >> 1, scratch, true).host;
  if (const int shadow = d_shadow_host(d); shadow >= 0)
    return static_cast<unsigned>(shadow);
  const unsigned host = read_q(d >> 1, scratch).host;
  // DUP Dinto, Vhost.D[1] (the scalar form clears the upper half).
  const int shadow = take_d_shadow(d);
  const unsigned into = shadow >= 0 ? static_cast<unsigned>(shadow) : scratch;
  emit(enc::vec::dup_scalar(3, into, host, 1));
  return into;
}

unsigned A32Compiler::d_use_twice(unsigned d, unsigned scratch) {
  const unsigned host = read_q(d >> 1, scratch, (d & 1U) == 0U).host;
  emit(enc::vec::dup_element(true, 3, scratch, host, d & 1U));
  return scratch;
}

void A32Compiler::d_write(unsigned d, unsigned result) {
  // The other half is kept: the shadow of the high half survives a write of
  // the low half.
  const auto destination = write_q(d >> 1, true, 2, true);
  if ((d & 1U) == 0U) {
    emit(enc::vec::ins_element(3, destination.host, 0, result, 0));
    q_done(destination, d >> 1);
    return;
  }
  const std::size_t entry = find_d_shadow(d);
  if (entry != d_shadows_.size() && destination.resident &&
      resident_vector_hosts[d_shadows_[entry].slot] == result) {
    // The operation wrote the shadow itself: Q n takes it where it is read.
    d_shadows_[entry].dirty = true;
    return;
  }
  emit(enc::vec::ins_element(3, destination.host, 1, result, 0));
  q_done(destination, d >> 1);
  // Whatever the shadow held, the lane has a newer value.
  if (entry != d_shadows_.size())
    release_d_shadow(entry);
}

int A32Compiler::s_shadow_host(unsigned s) noexcept {
  if (!s_shadowing_)
    return -1;
  for (std::size_t slot = 0; slot < s_shadows_.size(); ++slot) {
    if (s_shadows_[slot].s != static_cast<int>(s))
      continue;
    s_shadows_[slot].used = ++s_shadow_clock_;
    s_shadow_pinned_ |= 1U << slot;
    return static_cast<int>(s_shadow_hosts[slot]);
  }
  return -1;
}

unsigned A32Compiler::s_use(unsigned s, unsigned scratch) {
  if (const int shadow = s_shadow_host(s); shadow >= 0)
    return static_cast<unsigned>(shadow);
  const unsigned host = read_q(s >> 2, scratch, (s & 2U) == 0U).host;
  if ((s & 3U) == 0U)
    return host;
  const unsigned into = s_shadowing_ ? take_s_shadow(s) : scratch;
  emit(enc::vec::dup_scalar(2, into, host, s & 3U));
  return into;
}

void A32Compiler::s_write(unsigned s, unsigned result) {
  bool shadowed = false;
  for (std::size_t slot = 0; slot < s_shadows_.size(); ++slot)
    if (s_shadows_[slot].s == static_cast<int>(s))
      shadowed = s_shadowing_ && s_shadow_hosts[slot] == result;
  if (!shadowed)
    forget_s_shadow(s);
  /* The fallback of a Q register that has no host is not a shadow's while
   * the instruction may use them: V6, which it has read by now. */
  // Lanes 2 and 3 are the high half of the Q register, D(2n+1).
  const auto destination =
      write_q(s >> 2, true, s_shadowing_ ? 6U : 2U, (s & 2U) == 0U);
  emit(enc::vec::ins_element(2, destination.host, s & 3U, result, 0));
  q_done(destination, s >> 2);
}

// ---------------------------------------------------------------------------
// S shadows.

namespace {

enum class ShadowEffect : std::uint8_t {
  /* Leaves the shadows' registers and the S registers alone. A TLB miss
   * preserves them (the bridge saves V0-V7); a core register access across
   * a page takes the library, and the staged copy through V0-V3
   * (emit_crossing_cold) serves only the vector loads, which forget them. */
  keep,
  /* VLDR of one S register, whose value the shadow takes. */
  load,
  /* An unconditional single-precision VFP operation, which may use them. */
  use,
  /* Anything else. */
  forget,
};

ShadowEffect shadow_effect(const aarch32::Instruction &inst) noexcept {
  if (inst.status == aarch32::Status::nop)
    return ShadowEffect::keep;
  if (inst.status != aarch32::Status::ok)
    return ShadowEffect::forget;
  switch (op_info(inst.form).op) {
  case Op::adc: case Op::add: case Op::addw: case Op::adr: case Op::and_:
  case Op::bic: case Op::cmn: case Op::cmp: case Op::eor: case Op::mov:
  case Op::mvn: case Op::orn: case Op::orr: case Op::rsb: case Op::rsc:
  case Op::sbc: case Op::sub: case Op::subw: case Op::teq: case Op::tst:
  case Op::movw: case Op::movt:
  case Op::bfc: case Op::bfi: case Op::sbfx: case Op::ubfx: case Op::clz:
  case Op::rbit: case Op::rev: case Op::rev16: case Op::revsh: case Op::sxtb:
  case Op::sxth: case Op::uxtb: case Op::uxth: case Op::sxtab: case Op::sxtah:
  case Op::uxtab: case Op::uxtah: case Op::sxtb16: case Op::uxtb16:
  case Op::sxtab16: case Op::uxtab16: case Op::pkh: case Op::sel:
  case Op::mul: case Op::mla: case Op::mls: case Op::umull: case Op::umlal:
  case Op::smull: case Op::smlal: case Op::umaal: case Op::sdiv:
  case Op::udiv: case Op::smla_xy: case Op::smul_xy: case Op::smlal_xy:
  case Op::smlaw: case Op::smulw: case Op::smlad: case Op::smlsd:
  case Op::smuad: case Op::smusd: case Op::smlald: case Op::smlsld:
  case Op::smmla: case Op::smmls: case Op::smmul:
  case Op::qadd: case Op::qsub: case Op::qdadd: case Op::qdsub:
  case Op::ssat: case Op::usat:
  case Op::b: case Op::bl: case Op::blx: case Op::bx: case Op::cbz:
  case Op::cbnz: case Op::svc: case Op::bkpt: case Op::mrs: case Op::msr:
  case Op::nop: case Op::dmb: case Op::dsb: case Op::isb: case Op::clrex:
  case Op::it:
    return ShadowEffect::keep;
  case Op::ldr: case Op::ldrb: case Op::ldrh: case Op::ldrsb: case Op::ldrsh:
  case Op::ldrd: case Op::ldm: case Op::str: case Op::strb: case Op::strh:
  case Op::strd: case Op::stm: case Op::ldrt: case Op::ldrbt: case Op::ldrht:
  case Op::ldrsbt: case Op::ldrsht: case Op::strt: case Op::strbt:
  case Op::strht: case Op::lda: case Op::ldab: case Op::ldah: case Op::stl:
  case Op::stlb: case Op::stlh: case Op::tb: case Op::prefetch:
    return ShadowEffect::keep;
  case Op::vector:
    break;
  default:
    return ShadowEffect::forget;
  }
  const auto &v = vector_info(inst.form);
  switch (v.mnemonic) {
  case VM::vmrs: case VM::vmsr: case VM::vstr:
    return ShadowEffect::keep;
  default:
    break;
  }
  if (inst.cond < 14U || !v.vfp || v.dp)
    return ShadowEffect::forget;
  switch (v.mnemonic) {
  case VM::vldr:
    return ShadowEffect::load;
  case VM::vabs: case VM::vneg: case VM::vsqrt: case VM::vadd: case VM::vsub:
  case VM::vmul: case VM::vdiv: case VM::vnmul: case VM::vmla: case VM::vmls:
  case VM::vnmla: case VM::vnmls: case VM::vfma: case VM::vfms:
  case VM::vfnma: case VM::vfnms: case VM::vcmp: case VM::vcmpe:
    return ShadowEffect::use;
  case VM::vcvt: case VM::vcvtr:
    return v.variant == Variant::siv || v.variant == Variant::uiv ||
                   v.variant == Variant::vi
               ? ShadowEffect::use
               : ShadowEffect::forget;
  case VM::vmov:
    return v.variant == Variant::tos || v.variant == Variant::s ||
                   v.variant == Variant::r || v.variant == Variant::i
               ? ShadowEffect::use
               : ShadowEffect::forget;
  default:
    return ShadowEffect::forget;
  }
}

} // namespace

void A32Compiler::begin_s_shadows() {
  s_shadow_pinned_ = 0;
  s_shadowing_ = false;
  /* Without vector residency a Q register is staged in a fallback, V2
   * among them. */
  const bool enabled = !track_direct_stores_;
  const auto &inst = cur().inst;
  switch (shadow_effect(inst)) {
  case ShadowEffect::keep:
    break;
  case ShadowEffect::load:
    forget_s_shadow(static_cast<unsigned>(inst.operands.d));
    s_shadowing_ = enabled;
    break;
  case ShadowEffect::use:
    s_shadowing_ = enabled;
    break;
  case ShadowEffect::forget:
    forget_s_shadows();
    break;
  }
}

void A32Compiler::forget_s_shadows() noexcept {
  for (auto &shadow : s_shadows_)
    shadow.s = -1;
}

void A32Compiler::forget_s_shadow(unsigned s) noexcept {
  for (auto &shadow : s_shadows_)
    if (shadow.s == static_cast<int>(s))
      shadow.s = -1;
}

unsigned A32Compiler::take_s_shadow(unsigned s) noexcept {
  std::size_t chosen = s_shadows_.size();
  for (std::size_t slot = 0; slot < s_shadows_.size(); ++slot)
    if (s_shadows_[slot].s == static_cast<int>(s))
      chosen = slot;
  if (chosen == s_shadows_.size()) {
    for (std::size_t slot = 0; slot < s_shadows_.size(); ++slot) {
      if ((s_shadow_pinned_ & (1U << slot)) != 0U)
        continue;
      if (chosen == s_shadows_.size() || s_shadows_[slot].s < 0 ||
          (s_shadows_[chosen].s >= 0 &&
           s_shadows_[slot].used < s_shadows_[chosen].used))
        chosen = slot;
      if (s_shadows_[chosen].s < 0)
        break;
    }
  }
  s_shadows_[chosen] = {.s = static_cast<int>(s), .used = ++s_shadow_clock_};
  s_shadow_pinned_ |= 1U << chosen;
  return s_shadow_hosts[chosen];
}

// ---------------------------------------------------------------------------
// D shadows.

namespace {

enum class DShadowEffect : std::uint8_t {
  /* Neither reads nor writes the vectors but through the register views, and
   * runs whatever the flags are. */
  keep,
  /* An unconditional VFP instruction on a double, or a conversion, which may
   * use and make shadows. */
  use,
  /* Anything else: the shadows are written back first. */
  forget,
};

DShadowEffect d_shadow_effect(const aarch32::Instruction &inst) noexcept {
  if (inst.status == aarch32::Status::nop)
    return DShadowEffect::keep;
  if (inst.status != aarch32::Status::ok)
    return DShadowEffect::forget;
  switch (op_info(inst.form).op) {
  case Op::vector:
    break;
  case Op::adc: case Op::add: case Op::addw: case Op::adr: case Op::and_:
  case Op::bic: case Op::cmn: case Op::cmp: case Op::eor: case Op::mov:
  case Op::mvn: case Op::orn: case Op::orr: case Op::rsb: case Op::rsc:
  case Op::sbc: case Op::sub: case Op::subw: case Op::teq: case Op::tst:
  case Op::movw: case Op::movt:
  case Op::bfc: case Op::bfi: case Op::sbfx: case Op::ubfx: case Op::clz:
  case Op::rbit: case Op::rev: case Op::rev16: case Op::revsh: case Op::sxtb:
  case Op::sxth: case Op::uxtb: case Op::uxth: case Op::sxtab: case Op::sxtah:
  case Op::uxtab: case Op::uxtah: case Op::sxtb16: case Op::uxtb16:
  case Op::sxtab16: case Op::uxtab16: case Op::pkh: case Op::sel:
  case Op::mul: case Op::mla: case Op::mls: case Op::umull: case Op::umlal:
  case Op::smull: case Op::smlal: case Op::umaal: case Op::sdiv:
  case Op::udiv: case Op::smla_xy: case Op::smul_xy: case Op::smlal_xy:
  case Op::smlaw: case Op::smulw: case Op::smlad: case Op::smlsd:
  case Op::smuad: case Op::smusd: case Op::smlald: case Op::smlsld:
  case Op::smmla: case Op::smmls: case Op::smmul:
  case Op::qadd: case Op::qsub: case Op::qdadd: case Op::qdsub:
  case Op::ssat: case Op::usat:
  case Op::b: case Op::bl: case Op::blx: case Op::bx: case Op::cbz:
  case Op::cbnz: case Op::svc: case Op::bkpt: case Op::mrs: case Op::msr:
  case Op::nop: case Op::dmb: case Op::dsb: case Op::isb: case Op::clrex:
  case Op::it:
  case Op::ldr: case Op::ldrb: case Op::ldrh: case Op::ldrsb: case Op::ldrsh:
  case Op::ldrd: case Op::ldm: case Op::str: case Op::strb: case Op::strh:
  case Op::strd: case Op::stm: case Op::ldrt: case Op::ldrbt: case Op::ldrht:
  case Op::ldrsbt: case Op::ldrsht: case Op::strt: case Op::strbt:
  case Op::strht: case Op::lda: case Op::ldab: case Op::ldah: case Op::stl:
  case Op::stlb: case Op::stlh: case Op::tb: case Op::prefetch:
    /* The only thing a conditional one adds is a skipped arm, in which a
     * write-back it made would not run. */
    return DShadowEffect::keep;
  default:
    return DShadowEffect::forget;
  }
  const auto &v = vector_info(inst.form);
  if (v.mnemonic == VM::vmrs || v.mnemonic == VM::vmsr)
    return DShadowEffect::keep;
  /* In a conditional body a write-back would run on one arm only. */
  if (inst.cond < 14U || !v.vfp)
    return DShadowEffect::forget;
  switch (v.mnemonic) {
  case VM::vabs: case VM::vneg: case VM::vsqrt: case VM::vadd: case VM::vsub:
  case VM::vmul: case VM::vdiv: case VM::vnmul: case VM::vmla: case VM::vmls:
  case VM::vnmla: case VM::vnmls: case VM::vfma: case VM::vfms:
  case VM::vfnma: case VM::vfnms: case VM::vcmp: case VM::vcmpe:
  case VM::vldr: case VM::vstr:
    return v.dp ? DShadowEffect::use : DShadowEffect::keep;
  case VM::vcvt: case VM::vcvtr:
    return DShadowEffect::use;
  case VM::vmov:
    return v.variant == Variant::r || v.variant == Variant::i
               ? (v.dp ? DShadowEffect::use : DShadowEffect::keep)
               : DShadowEffect::keep;
  default:
    return DShadowEffect::forget;
  }
}

} // namespace

void A32Compiler::begin_d_shadows() {
  d_shadow_pinned_ = 0;
  d_shadowing_ = false;
  switch (d_shadow_effect(cur().inst)) {
  case DShadowEffect::keep:
    break;
  case DShadowEffect::use:
    /* Without vector residency a Q register is staged in a fallback. The
     * planning pass of a loop holds no shadow, so that it binds every Q
     * register the body uses: one that got no slot there is not published at
     * the back edge, and the pass that emits would reload it from the
     * vectors on every lap. */
    d_shadowing_ = gpr_cache_enabled_ && !track_direct_stores_ && !probing_;
    break;
  case DShadowEffect::forget:
    forget_d_shadows();
    break;
  }
}

std::size_t A32Compiler::find_d_shadow(unsigned d) const noexcept {
  for (std::size_t entry = 0; entry < d_shadows_.size(); ++entry)
    if (d_shadows_[entry].d == static_cast<int>(d))
      return entry;
  return d_shadows_.size();
}

void A32Compiler::forget_d_shadows() {
  for (std::size_t entry = 0; entry < d_shadows_.size(); ++entry) {
    if (d_shadows_[entry].d < 0)
      continue;
    write_back_d_shadow(entry);
    release_d_shadow(entry);
  }
}

void A32Compiler::drop_d_shadow(unsigned d, bool write_back) {
  const std::size_t entry = find_d_shadow(d);
  if (entry == d_shadows_.size())
    return;
  if (write_back)
    write_back_d_shadow(entry);
  release_d_shadow(entry);
}

/* Q n takes the high half from the shadow. The slot of Q n is resident and
 * dirty whenever the shadow is. */
void A32Compiler::write_back_d_shadow(std::size_t entry) {
  auto &shadow = d_shadows_[entry];
  if (!shadow.dirty)
    return;
  shadow.dirty = false;
  const auto slot = find_vector_slot(static_cast<unsigned>(shadow.d) >> 1);
  if (!slot)
    return;
  emit(enc::vec::ins_element(3, resident_vector_hosts[*slot], 1,
                             resident_vector_hosts[shadow.slot], 0));
}

void A32Compiler::release_d_shadow(std::size_t entry) noexcept {
  auto &shadow = d_shadows_[entry];
  if (shadow.d < 0)
    return;
  vector_slots_[shadow.slot] = {};
  shadow = {};
  d_shadow_pinned_ &= ~(1U << entry);
}

int A32Compiler::d_shadow_host(unsigned d) noexcept {
  if (!d_shadowing_)
    return -1;
  const std::size_t entry = find_d_shadow(d);
  if (entry == d_shadows_.size())
    return -1;
  d_shadows_[entry].used = ++d_shadow_clock_;
  d_shadow_pinned_ |= 1U << entry;
  return static_cast<int>(resident_vector_hosts[d_shadows_[entry].slot]);
}

int A32Compiler::take_d_shadow(unsigned d) {
  if (!d_shadowing_)
    return -1;
  if (const int host = d_shadow_host(d); host >= 0)
    return host;
  /* A free entry takes an unbound slot, the nearest the end (the Q registers
   * take them from the start); with none, the least recently used entry the
   * instruction does not read gives up its own. */
  std::size_t free_entry = d_shadows_.size();
  std::size_t lru_entry = d_shadows_.size();
  for (std::size_t entry = 0; entry < d_shadows_.size(); ++entry) {
    if ((d_shadow_pinned_ & (1U << entry)) != 0U)
      continue;
    if (d_shadows_[entry].d < 0) {
      if (free_entry == d_shadows_.size())
        free_entry = entry;
    } else if (lru_entry == d_shadows_.size() ||
               d_shadows_[entry].used < d_shadows_[lru_entry].used) {
      lru_entry = entry;
    }
  }
  std::size_t slot = vector_slots_.size();
  if (free_entry != d_shadows_.size())
    for (std::size_t index = vector_slots_.size();
         index-- > pinned_vector_slot_count;)
      if (vector_slots_[index].guest == unbound_guest) {
        slot = index;
        break;
      }
  std::size_t chosen = free_entry;
  if (slot != vector_slots_.size()) {
    vector_slots_[slot] = {.guest = reserved_guest};
  } else if (lru_entry != d_shadows_.size()) {
    chosen = lru_entry;
    slot = d_shadows_[chosen].slot;
    write_back_d_shadow(chosen);
  } else {
    return -1;
  }
  d_shadows_[chosen] = {.d = static_cast<int>(d), .slot = slot,
                        .used = ++d_shadow_clock_, .dirty = false};
  d_shadow_pinned_ |= 1U << chosen;
  return static_cast<int>(resident_vector_hosts[slot]);
}

unsigned A32Compiler::d_result(unsigned d) {
  if ((d & 1U) != 0U)
    if (const int shadow = take_d_shadow(d); shadow >= 0)
      return static_cast<unsigned>(shadow);
  return scratch_result;
}

/* A Q register that has no slot takes one a shadow holds, unless the
 * instruction reads it. */
void A32Compiler::ensure_q_slot(unsigned q) {
  if (!gpr_cache_enabled_ || find_vector_slot(q))
    return;
  for (std::size_t index = pinned_vector_slot_count;
       index < vector_slots_.size(); ++index)
    if (vector_slots_[index].guest == unbound_guest)
      return;
  std::size_t chosen = d_shadows_.size();
  for (std::size_t entry = 0; entry < d_shadows_.size(); ++entry) {
    if (d_shadows_[entry].d < 0 || (d_shadow_pinned_ & (1U << entry)) != 0U)
      continue;
    if (chosen == d_shadows_.size() ||
        d_shadows_[entry].used < d_shadows_[chosen].used)
      chosen = entry;
  }
  if (chosen == d_shadows_.size())
    return;
  write_back_d_shadow(chosen);
  release_d_shadow(chosen);
}

void A32Compiler::snapshot_d_shadows(ColdPath &path) const noexcept {
  path.pending_count = 0;
  for (const auto &shadow : d_shadows_) {
    if (shadow.d < 0 || !shadow.dirty)
      continue;
    const auto slot = find_vector_slot(static_cast<unsigned>(shadow.d) >> 1);
    if (!slot)
      continue;
    path.pending[2U * path.pending_count] = static_cast<std::uint8_t>(*slot);
    path.pending[2U * path.pending_count + 1U] =
        static_cast<std::uint8_t>(shadow.slot);
    ++path.pending_count;
  }
}

/* Called as the exit stores the Q registers of `mask`: the ones that wait for
 * a shadow take it. The path the exit belongs to has its own shadows, as they
 * were where it was made (exit_pending_); an exit on the hot path has the
 * ones held now. */
void A32Compiler::flush_d_shadows_for_exit(std::uint32_t mask) {
  const auto write = [&](std::size_t q_slot, std::size_t shadow_slot) {
    if ((mask & (std::uint32_t{1} << q_slot)) != 0U)
      emit(enc::vec::ins_element(3, resident_vector_hosts[q_slot], 1,
                                 resident_vector_hosts[shadow_slot], 0));
  };
  if (exit_pending_set_) {
    for (std::size_t index = 0; index < exit_pending_count_; ++index)
      write(exit_pending_[2U * index], exit_pending_[2U * index + 1U]);
    return;
  }
  for (const auto &shadow : d_shadows_) {
    if (shadow.d < 0 || !shadow.dirty)
      continue;
    if (const auto slot = find_vector_slot(static_cast<unsigned>(shadow.d) >> 1))
      write(*slot, shadow.slot);
  }
}

// ---------------------------------------------------------------------------
// The floating-point environment.

void A32Compiler::touch_fp_environment() {
  touch_vectors();
  mark_native_fp();
}

/* The Standard FPSCR value is the guest's AHP and FZ16 with FZ and DN set.
 * CpuState::a32_fp_standard says which one the host FPCR holds while the
 * native environment is active, as it does for the gadget engine, and the
 * executor clears it where it activates the environment. Where the
 * translation does not know the mode it tests the byte and writes the FPCR
 * only if the mode differs; an exit leaves the FPCR as it is. */
/* The host FPCR takes the Standard value or the guest's, without a record. */
void A32Compiler::emit_fp_write(bool standard) {
  emitter_.load_w(0, 15, offsetof(CpuState, fpcr));
  if (standard) {
    emit(enc::movz(1, fpcr_guest_kept_bits >> 16, 1));
    emit(enc::and_(0, 0, 1));
    emit(enc::orr_i(0, 0, *enc::logical_immediate_field(fpcr_standard_bits)));
  }
  emit(0xd51b'4400U); // msr fpcr, x0
}

void A32Compiler::set_fp_mode(bool standard) {
  const auto wanted = standard ? FpMode::standard : FpMode::guest;
  if (!standard)
    ++guest_fp_mode_ops_;
  if (fp_mode_ == wanted)
    return;
  Arm64Emitter::Label done{};
  const bool tested = fp_mode_ == FpMode::unknown;
  if (tested) {
    done = make_label();
    emitter_.load_b(0, 15, offsetof(CpuState, a32_fp_standard));
    emitter_.compare_zero(done, 0, false, standard);
  }
  emit_fp_write(standard);
  if (standard) {
    emitter_.load_constant(1, 1);
    emitter_.store_b(1, 15, offsetof(CpuState, a32_fp_standard));
  } else {
    emitter_.store_b(31, 15, offsetof(CpuState, a32_fp_standard));
  }
  if (tested)
    bind(done);
  fp_mode_ = wanted;
}

/* The word of a Neon data-processing or structure instruction in the A32
 * layout (a Thumb word has its U bit apart from the rest). */
std::uint32_t A32Compiler::neon_word() const noexcept {
  const auto word = cur().inst.word;
  if (!thumb_)
    return word;
  if ((word & 0xff00'0000U) == 0xf900'0000U)
    return 0xf400'0000U | (word & 0x00ff'ffffU);
  return 0xf200'0000U | (((word >> 28) & 1U) << 24) | (word & 0x00ff'ffffU);
}

// ---------------------------------------------------------------------------
// The dispatch.

A32Compiler::Flow A32Compiler::emit_vector(const OpInfo &info) {
  touch_vectors();
  const auto &v = vector_info(cur().inst.form);
  if (v.mnemonic == VM::none) {
    exit_illegal();
    return Flow::end;
  }
  if (vector_memory(v.mnemonic))
    return emit_vector_memory(v);
  if (v.vfp)
    return emit_vfp(info, v);
  return emit_neon(v);
}

} // namespace uml::cpu::arm64::jit::a32
