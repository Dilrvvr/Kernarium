// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "cpu/arm64/jit/jit_runtime_contract.hpp"
#include "cpu/arm64/sme_profile.hpp"
#include "cpu/engine.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace uml::cpu::arm64::jit {

namespace a32 {
class A32Compiler;
}

/* What the linked exits of one translation emitted, for a compiler that
 * counts them (count_link_exits): the direct and the indirect exits apart,
 * each with the link record it names or without one, the direct exits whose
 * first fall-through leaves a fallback to return (first_fallbacks), and the
 * words of the link counter's increments. Narrow, as the A32 compiler holds
 * them in every build. */
struct LinkExitCounts final {
  using Count = std::uint16_t;
  Count direct_with_record{};
  Count direct_without_record{};
  Count indirect_with_record{};
  Count indirect_without_record{};
  Count first_fallbacks{};
  Count traffic_words{};
};

namespace arm64 = ::uml::cpu::arm64;
using ::uml::cpu::ArmFeature;
using ::uml::cpu::ArmFeatureSet;
using ::uml::cpu::host_capabilities;

/*
 * Family emitters live in separate translation units.  This small bridge
 * deliberately hides the executor's concrete Arm64Emitter: family code sees
 * only the operations needed to translate an instruction and cannot reach
 * executor/cache state.
 */
class JitCompilerFamilies {
  /* The AArch32 compiler (jit/a32) keeps its guest registers in the same
   * bindings and flag state, and branches over conditional bodies on them. */
  friend class a32::A32Compiler;

protected:
  using Event = ::uml::cpu::EngineEvent;
  using Label = std::size_t;

  JitCompilerFamilies() = default;

  /* The capabilities of the host that this compilation lowers for, read
   * where the compiler is made and not at every use: a lookup of the active
   * capabilities is a thread-local lookup, a call on Apple hosts, and a
   * compilation is made and run under one set (the executor's scope). This
   * hides the free function of the same name for the code of a family and
   * of the compilers. */
  [[nodiscard]] const ::uml::cpu::HostCapabilities &
  host_capabilities() const noexcept {
    return host_;
  }

  void attach_family_emitter(void *emitter, bool *native_fp,
                             bool enable_gpr_cache) noexcept;
  void attach_link_resolver(void *context, LinkResolver resolver) noexcept;
  /* The translation keeps its core registers in the host across every link:
   * a successor finds them in their hosts, a block entered from the executor
   * loads them all before its internal entry, and every return to the
   * executor writes all of them back. Its link sequences use x10 and x11,
   * which no binding holds, and a pair of bindings is written back with one
   * store. */
  void keep_gprs_across_links() noexcept {
    resident_across_links_ = true;
    link_pointer_ = 10U;
    link_scratch_ = 11U;
  }
  [[nodiscard]] bool gprs_kept_across_links() const noexcept {
    return resident_across_links_;
  }
  /* The write-back of all fifteen core registers that a translation with
   * kept registers makes at each of its exits is one shared subroutine of
   * the translation, called with BL, instead of a copy at every exit. The
   * owner emits its body where bulk_flush_label_ asks for it. */
  void share_gpr_write_back() noexcept { bulk_gpr_flush_ = true; }
  /* The cold paths of an AArch32 translation with kept registers are one
   * routine outside it (jit_a32_cold.S), which a site reaches through the
   * translation's veneer, called with BL and a record behind the call. The
   * owner emits the veneer where cold_call_label_ asks for it. */
  void share_cold_paths() noexcept { shared_cold_paths_ = true; }
  /* Every link the translation takes adds one to the chain's count
   * (JitChainState::link_transitions): three words at the link, for the
   * measurement build's executor to ask for. */
  void count_link_transitions(bool count) noexcept {
    count_link_transitions_ = count;
  }
  /* The exits and link-counter words each linked exit adds to `sink`, which
   * the caller zeroes; null counts nothing, as the A64 compiler does. */
  void count_link_exits(LinkExitCounts *sink) noexcept { link_exit_counts_ = sink; }
  void begin_link_observation() noexcept;
  [[nodiscard]] std::size_t direct_link_refusals() const noexcept;
  [[nodiscard]] std::size_t indirect_link_refusals() const noexcept;
  void attach_indirect_link_resolver(
      void *context, IndirectLinkResolver resolver) noexcept;

  /* The mode the translation is compiled for: the guest SVCR mode (svcr_sm,
   * svcr_za) and translation_mode_tbi, which strips the top byte of every
   * non-SP data address inline. Its links and indirect sites use
   * translation_key() with it. */
  void set_translation_mode(std::uint8_t mode) noexcept {
    sme_mode_ = static_cast<std::uint8_t>(mode & svcr_mask);
    top_byte_ignore_ = (mode & translation_mode_tbi) != 0U;
  }
  [[nodiscard]] std::uint8_t sme_mode() const noexcept { return sme_mode_; }
  [[nodiscard]] std::uint8_t translation_mode() const noexcept {
    return static_cast<std::uint8_t>(
        sme_mode_ | (top_byte_ignore_ ? translation_mode_tbi : 0U));
  }
  [[nodiscard]] bool top_byte_ignore() const noexcept {
    return top_byte_ignore_;
  }
  [[nodiscard]] bool streaming_translation() const noexcept {
    return (sme_mode_ & svcr_sm) != 0U;
  }

  void emit(std::uint32_t instruction);
  [[nodiscard]] Label make_label();
  void bind(Label label);
  void branch_condition(Label label, unsigned condition);
  void compare_zero(Label label, unsigned reg, bool is_64_bit, bool nonzero);
  void test_zero(Label label, unsigned reg, unsigned bit, bool nonzero);
  void load_constant(unsigned destination, std::uint64_t value);
  void load_literal_constant(unsigned destination, std::uint64_t value);
  void load_x(unsigned destination, unsigned base, std::size_t offset);
  void store_x(unsigned source, unsigned base, std::size_t offset);
  void load_q(unsigned destination, unsigned base, std::size_t offset);
  void store_q(unsigned source, unsigned base, std::size_t offset);
  void return_constant(Event event, std::size_t instructions);
  void return_dynamic(std::size_t instructions);
  void load_gpr(unsigned host, unsigned guest, bool stack_pointer);
  void store_gpr(unsigned host, unsigned guest, bool stack_pointer);

  struct NativeGpr final {
    unsigned host{};
    bool resident{};
  };

  [[nodiscard]] bool gpr_slots_unbound() const noexcept;
  /* A translation compiled without the register cache (the store-tracked
   * variant) can hold it open for one stretch of straight-line code: the
   * stretch binds the hosts that the store record of such a translation
   * leaves alone (x3 and x4 are its scratch), and the end of it writes every
   * dirty binding back and forgets them all, so the code on either side of it
   * sees the translation's own rules. */
  void begin_scratch_gpr_window() noexcept;
  void end_scratch_gpr_window();
  /* The registers a stretch binds, which every compilation can hold. */
  static constexpr std::size_t scratch_window_first = 2;
  static constexpr std::size_t scratch_window_size = 13;
  /* No guest register is bound to a host one: at a translation's first
   * instruction, or at any in a translation compiled without the cache. */
  [[nodiscard]] bool no_gprs_bound() const noexcept;
  [[nodiscard]] constexpr std::size_t gpr_slot_capacity() const noexcept {
    return gpr_host_limit_;
  }

  [[nodiscard]] NativeGpr read_native_gpr(unsigned guest,
                                          bool stack_pointer,
                                          unsigned fallback);
  [[nodiscard]] NativeGpr write_native_gpr(unsigned guest,
                                           bool stack_pointer,
                                           bool reads_old,
                                           unsigned fallback);
  void commit_native_gpr(NativeGpr value, unsigned guest,
                         bool stack_pointer);

  /* The host register of `guest` when it is bound and loaded in the slot of
   * its own number, as every core register of an AArch32 translation that
   * keeps them across links is: what read_native_gpr() answers there, without
   * the search. write_own_slot() marks the binding written, as
   * write_native_gpr() does. */
  [[nodiscard]] std::optional<unsigned>
  read_own_slot(unsigned guest) const noexcept {
    if (!gpr_cache_enabled_ || guest >= gpr_slots_.size())
      return std::nullopt;
    const auto &slot = gpr_slots_[guest];
    if (slot.guest != guest || slot.stack_pointer || !slot.loaded)
      return std::nullopt;
    return gpr_host(guest);
  }
  [[nodiscard]] std::optional<unsigned>
  write_own_slot(unsigned guest) noexcept {
    const auto host = read_own_slot(guest);
    if (host)
      gpr_slots_[guest].dirty = true;
    return host;
  }

  struct NativeVector final {
    unsigned host{};
    bool resident{};
  };

  [[nodiscard]] std::optional<unsigned>
  constrained_vector_source(std::uint32_t instruction) const noexcept;
  void pin_constrained_vector(unsigned guest) noexcept;
  struct ConsecutiveVectorList final {
    unsigned first{};
    unsigned count{};
  };
  [[nodiscard]] std::optional<ConsecutiveVectorList>
  consecutive_vector_list(std::uint32_t instruction) const noexcept;
  [[nodiscard]] bool
  pin_consecutive_vector_list(unsigned first, unsigned count) noexcept;
  [[nodiscard]] NativeVector read_native_vector(unsigned guest,
                                                unsigned fallback);
  [[nodiscard]] NativeVector
  read_constrained_native_vector(unsigned guest, unsigned fallback);
  [[nodiscard]] NativeVector write_native_vector(unsigned guest,
                                                 bool reads_old,
                                                 unsigned fallback);
  void commit_native_vector(NativeVector value, unsigned guest);
  /*
   * These emit instruction with its Rn (bits 5-9), Rm and Rd (bits 0-4)
   * fields naming native vector bindings. Operands bind in the order
   * listed, each from the fallback host register given when the cache is
   * full, and an operand naming an earlier operand's register shares its
   * binding.
   *
   * Unary: Rn (v1), then Rd (v0), whose old value is loaded when
   * reads_destination is set.
   */
  void emit_native_vector_unary(std::uint32_t instruction,
                                bool reads_destination);
  /* Binary: Rn, Rm in bits 16-20, then Rd, whose old value is loaded when
   * reads_destination is set. The fallbacks default to v0, v1 and v2; the
   * floating forms, PMULL and three-register SHA3 pass v1, v2 and v0. */
  struct BinaryFallbacks final {
    unsigned left;
    unsigned right;
    unsigned destination;
  };
  void emit_native_vector_binary(
      std::uint32_t instruction, bool reads_destination,
      BinaryFallbacks fallbacks = {.left = 0U, .right = 1U, .destination = 2U});
  /* By element, with Rm in bits 16-19: Rm from the constrained v0-v15
   * bindings (v2), Rn (v1), then Rd, which is read (v0). */
  void emit_native_vector_by_element(std::uint32_t instruction);
  /* Accumulating: Rd, which is read (v0), Rn (v1), then, with has_second,
   * Rm in bits 16-20 (v2). */
  void emit_native_vector_accumulate(std::uint32_t instruction,
                                     bool has_second);

  [[nodiscard]] std::uint16_t dirty_gpr_mask() const noexcept;
  [[nodiscard]] std::uint32_t dirty_vector_mask() const noexcept;
  void set_exit_gpr_mask(std::uint16_t mask) noexcept;
  void set_exit_vector_mask(std::uint32_t mask) noexcept;
  void flush_exit_gprs();
  void spill_gprs_for_terminal_call();
  void flush_link_transition_state();

  void store_pc(std::uint64_t pc);
  enum class GuestFlagsState : unsigned char {
    memory,
    synchronized,
    host_dirty,
  };
  /*
   * Guest NZCV has three translation-time states:
   *   memory       CpuState is canonical; host NZCV is scratch.
   *   synchronized CpuState and host NZCV both contain the guest value.
   *   host_dirty   host NZCV is canonical; CpuState is stale.
   *
   * load_flags/store_flags retain their historical producer/consumer names,
   * but now move only when the state machine requires it.
   */
  void load_flags();
  void store_flags();
  void synchronize_flags();
  void spill_flags_for_internal_clobber();
  void flush_flags_for_exit();
  void assume_flags_in_memory() noexcept;
  [[nodiscard]] GuestFlagsState snapshot_flags() const noexcept;
  void publish_cold_flags(GuestFlagsState state);
  void read_flags(unsigned destination);
  void mark_native_fp() noexcept;
  void emit_linked_exit(std::uint64_t target, std::size_t count);
  /* `table`: a miss of both cells looks in the executor's table of trained
   * targets (JitIndirectTarget) before it leaves. */
  enum class IndirectTargetTable : std::uint8_t { none, aarch32, a64 };
  void emit_indirect_linked_exit(
      unsigned target_host, bool writes_link, std::uint64_t source_pc,
      std::size_t count, IndirectTargetTable table = IndirectTargetTable::none);

  [[nodiscard]] static bool
  recognized_simd_floating_indexed(std::uint32_t instruction) noexcept;
  [[nodiscard]] static bool
  valid_simd_floating_indexed(std::uint32_t instruction) noexcept;
  [[nodiscard]] static bool
  recognized_simd_integer_indexed(std::uint32_t instruction) noexcept;
  [[nodiscard]] static bool
  valid_simd_integer_indexed(std::uint32_t instruction) noexcept;

private:
  static constexpr unsigned unbound_guest = 32U;
  /* The CpuState offset of a vector binding's identity. */
  [[nodiscard]] static std::size_t
  vector_slot_offset(unsigned guest) noexcept;
  /* The first eight hold an A64 translation's registers; an AArch32
   * translation, whose guest has fifteen core registers, takes all of them
   * (x22-x28 are callee-saved, which its frame preserves). */
  static constexpr std::array<unsigned, 15> resident_gpr_hosts{
      3U, 4U, 5U, 6U, 7U, 12U, 13U, 17U, 22U, 23U, 24U, 25U, 26U, 27U, 28U};
  static constexpr std::size_t a64_gpr_hosts = 8;
  /* The host register of resident slot `index`: the table's, shifted by the
   * scratch window's first entry while one is open. */
  [[nodiscard]] unsigned gpr_host(std::size_t index) const noexcept {
    return resident_gpr_hosts[gpr_host_first_ + index];
  }
  /* x19-x21 carry linked-block state, and Darwin clears x18 when it
   * interrupts the thread. */
  static_assert([] {
    for (const auto host : resident_gpr_hosts)
      if (host >= 18U && host <= 21U)
        return false;
    return true;
  }());
  static_assert(resident_gpr_hosts.size() <= 16U,
                "the dirty masks are sixteen bits");
  /* The scratch window starts past x3 and x4. */
  static_assert(resident_gpr_hosts[0] == 3U && resident_gpr_hosts[1] == 4U &&
                scratch_window_first + scratch_window_size ==
                    resident_gpr_hosts.size());
  static constexpr std::size_t pinned_vector_slot_count = 2;
  static constexpr std::array<unsigned, 18> resident_vector_hosts{
      6U,  7U,  16U, 17U, 18U, 19U, 20U, 21U, 22U,
      23U, 24U, 25U, 26U, 27U, 28U, 29U, 30U, 31U};

  struct GprSlot final {
    unsigned guest{unbound_guest};
    bool stack_pointer{};
    bool loaded{};
    bool dirty{};
  };

  struct VectorSlot final {
    unsigned guest{unbound_guest};
    bool loaded{};
    bool dirty{};
  };

  [[nodiscard]] std::optional<std::size_t>
  find_gpr_slot(unsigned guest, bool stack_pointer) const noexcept;
  [[nodiscard]] std::optional<std::size_t>
  allocate_gpr_slot(unsigned guest, bool stack_pointer);
  [[nodiscard]] std::optional<std::size_t>
  find_vector_slot(unsigned guest) const noexcept;
  [[nodiscard]] std::optional<std::size_t>
  allocate_vector_slot(unsigned guest);
  void flush_gprs(std::uint16_t mask);
  /* The mask is all fifteen core registers, each in the host register that
   * the shared routines take it from. */
  [[nodiscard]] bool gprs_in_kept_hosts(std::uint16_t mask) const noexcept;
  void call_shared_cold_path();
  [[nodiscard]] bool shares_link_fallback(std::uint64_t key,
                                          std::size_t count) const noexcept;
  [[nodiscard]] static std::uint32_t cold_link_flags(std::uint64_t key,
                                                     std::size_t count) noexcept;
  void flush_vectors(std::uint32_t mask);
  /* Called with the mask before the stores of flush_vectors, for a
   * translation whose vector registers hold a value that has not reached
   * the register that is stored (the A32 translation's D shadows). */
  using VectorFlushPrelude = void (*)(void *, std::uint32_t);
  void attach_vector_flush_prelude(void *context,
                                   VectorFlushPrelude prelude) noexcept {
    vector_flush_context_ = context;
    vector_flush_prelude_ = prelude;
  }

  const ::uml::cpu::HostCapabilities &host_{::uml::cpu::host_capabilities()};
  std::array<GprSlot, resident_gpr_hosts.size()> gpr_slots_{};
  std::array<VectorSlot, resident_vector_hosts.size()> vector_slots_{};
  std::size_t gpr_host_limit_{a64_gpr_hosts};
  std::size_t gpr_host_first_{};
  std::size_t window_saved_limit_{};
  std::uint16_t exit_gpr_mask_{};
  bool resident_across_links_{};
  bool bulk_gpr_flush_{};
  bool shared_cold_paths_{};
  std::optional<std::size_t> bulk_flush_label_;
  std::optional<std::size_t> cold_call_label_;
  bool count_link_transitions_{};
  LinkExitCounts *link_exit_counts_{};
  unsigned link_pointer_{12U};
  unsigned link_scratch_{13U};
  std::uint32_t exit_vector_mask_{};
  GuestFlagsState guest_flags_state_{GuestFlagsState::memory};
  bool exit_gpr_mask_set_{};
  bool exit_vector_mask_set_{};
  bool gpr_cache_enabled_{};
  void *vector_flush_context_{};
  VectorFlushPrelude vector_flush_prelude_{};
  void *family_emitter_{};
  bool *family_native_fp_{};
  void *link_context_{};
  LinkResolver link_resolver_{};
  std::size_t direct_link_refusals_{};
  void *indirect_link_context_{};
  IndirectLinkResolver indirect_link_resolver_{};
  std::size_t indirect_link_refusals_{};
  std::uint8_t sme_mode_{};
  bool top_byte_ignore_{};
};

} // namespace uml::cpu::arm64::jit
