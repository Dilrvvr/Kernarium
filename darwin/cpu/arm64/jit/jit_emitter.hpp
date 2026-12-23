// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "jit_compile_arena.hpp"
#include "jit_runtime_contract.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

#if __has_feature(ptrauth_calls)
#include <ptrauth.h>
#endif

namespace uml::cpu::arm64 {

template <typename Function>
[[nodiscard]] Function sign_jit_function(void *pointer) noexcept {
#if __has_feature(ptrauth_calls)
  return reinterpret_cast<Function>(
      ptrauth_sign_unauthenticated(pointer, ptrauth_key_function_pointer, 0));
#else
  return reinterpret_cast<Function>(pointer);
#endif
}

[[nodiscard]] inline std::uintptr_t
callable_address(const void *pointer) noexcept {
#if __has_feature(ptrauth_calls)
  return reinterpret_cast<std::uintptr_t>(
      ptrauth_strip(pointer, ptrauth_key_function_pointer));
#else
  return reinterpret_cast<std::uintptr_t>(pointer);
#endif
}

class Arm64Emitter final {
public:
  using Label = std::size_t;
  using ExitFlush = void (*)(void *);
  using FlagClobber = void (*)(void *);

  enum class BranchKind {
    unconditional,
    conditional,
    compare_zero,
    compare_nonzero,
    test_zero,
    test_nonzero,
    /* A data word: the distance in words from itself to the label. */
    distance,
  };

  struct Patch final {
    std::size_t word;
    Label label;
    BranchKind kind;
  };

  struct StablePointerPatch final {
    std::size_t word;
    std::uint64_t value;
    unsigned destination;
    /* Set only for executor-owned link pointers, which the arena rewrites
     * as it stores the code. See JitRelocation in jit_runtime_contract.hpp.
     */
    bool relocatable{};
    JitRelocationKind kind{};
    std::uint64_t key{};
  };

  /* `arena`, when set, holds the emitter's containers (jit_compile_arena.hpp).
   * The finished words and relocations are valid while the emitter lives (a
   * container that outgrew the arena frees its heap buffer when the emitter
   * is destroyed) and never past the arena's next reset(). */
  explicit Arm64Emitter(std::size_t literal_range_words = std::size_t{1} << 18U,
                        jit::CompileArena *arena = nullptr) noexcept;

  [[nodiscard]] Label make_label();
  void bind(Label label);
  /* Whether anything emitted so far refers to a label that is not bound. */
  [[nodiscard]] bool referenced(Label label) const noexcept {
    return labels_[label] == unbound_referenced;
  }
  void emit_distance(Label label);
  void emit(std::uint32_t instruction);
  /* emit() in the caller's translation unit, for one that appends a word at
   * every turn. */
  void append_word(std::uint32_t word) { words_.push_back(word); }
  void attach_exit_flush(void *context, ExitFlush flush) noexcept;
  void attach_flag_clobber(void *context, FlagClobber clobber) noexcept;
  [[nodiscard]] std::size_t size() const noexcept;
  /* The word emitted at index. A branch or literal load is complete only
   * after finish(), so copy only a range for which patched() is false. */
  [[nodiscard]] std::uint32_t word(std::size_t index) const noexcept;
  [[nodiscard]] bool patched(std::size_t begin, std::size_t end) const noexcept;
  void branch(Label label);
  /* BL: calls the code at `label`, which returns through x30. */
  void branch_link(Label label);
  void branch_condition(Label label, unsigned condition);
  void compare_zero(Label label, unsigned reg, bool is_64_bit, bool nonzero);
  void test_zero(Label label, unsigned reg, unsigned bit, bool nonzero);
  void load_x(unsigned destination, unsigned base, std::size_t offset);
  void load_pair_x(unsigned first, unsigned second, unsigned base,
                   std::ptrdiff_t offset);
  void store_pair_x(unsigned first, unsigned second, unsigned base,
                    std::ptrdiff_t offset);
  void store_x(unsigned source, unsigned base, std::size_t offset);
  void load_w(unsigned destination, unsigned base, std::size_t offset);
  void store_w(unsigned source, unsigned base, std::size_t offset);
  void load_b(unsigned destination, unsigned base, std::size_t offset);
  void store_b(unsigned source, unsigned base, std::size_t offset);
  void load_q(unsigned destination, unsigned base, std::size_t offset);
  void store_q(unsigned source, unsigned base, std::size_t offset);
  void move_q(unsigned destination, unsigned source);
  void move_x(unsigned destination, unsigned source);
  void load_constant(unsigned destination, std::uint64_t value);
  void load_literal_constant(unsigned destination, std::uint64_t value);
  void load_stable_pointer(unsigned destination, std::uintptr_t value);
  void load_relocatable_pointer(unsigned destination, std::uintptr_t value,
                                JitRelocationKind kind, std::uint64_t key);
  void add_immediate(unsigned destination, unsigned source, unsigned immediate,
                     bool shift_12 = false);
  void subtract_immediate(unsigned destination, unsigned source,
                          unsigned immediate, bool shift_12 = false);
  void add_shifted(unsigned destination, unsigned left, unsigned right,
                   unsigned shift);
  void logical_shift_right_variable(unsigned destination, unsigned source,
                                    unsigned shift_register);
  void ubfm(unsigned destination, unsigned source, unsigned rotate,
            unsigned mask);
  void compare_register(unsigned left, unsigned right);
  void emit_internal_flag_clobber(std::uint32_t instruction);
  /* A host ABI call. In a streaming translation it first leaves streaming
   * mode, spilling the guest's vector state; every caller is a terminal
   * helper whose return reaches the epilogue. */
  void call(const void *function);
  void call_preserving_flags(const void *function);
  /* The same for a shared stub that is entered with BL and leaves to the
   * function, which returns to the stub's caller. */
  /* A BL whose target only the store knows: a trap word and a relocation
   * of `kind`, which ExecutableArena::store_block turns into the BL. */
  void branch_link_on_store(JitRelocationKind kind);
  void jump_preserving_flags(const void *function);
  void branch_register(unsigned reg);
  /* The CpuState::sme_host_mode the translation runs in
   * (jit::jit_sme_host_mode()). A nonzero mode puts the enter sequence at
   * the end of the external prologue, before the internal entry, and the
   * leave sequence before every host call and in the epilogue. */
  void set_sme_host_mode(std::uint8_t mode) noexcept {
    sme_host_mode_ = mode;
  }
  /* An extended frame also saves x22-x28, which an AArch32 translation uses
   * for its core registers. Every translation of a chain must agree on it. */
  void set_extended_frame(bool extended) noexcept {
    extended_frame_ = extended;
  }
  /* The frame's words are the shared routines of jit_a32_frame.S: the
   * prologue is three words that jump to them, the epilogue a jump to the
   * leave routine. Only an extended frame has them; `kept` loads the core
   * registers into the hosts of a translation that keeps them. */
  enum class SharedFrame : std::uint8_t { none, plain, kept };
  void set_shared_frame(SharedFrame frame) noexcept { shared_frame_ = frame; }
  void prologue();
  void epilogue();
  [[nodiscard]] bool has_epilogue() const noexcept {
    return epilogue_label_ != unbound;
  }
  [[nodiscard]] unsigned pool_padding_words() const noexcept {
    return pool_padding_words_;
  }
  void return_constant(Event event, std::size_t instructions);
  void return_dynamic(std::size_t instructions);
  [[nodiscard]] std::span<const std::uint32_t> finish();

  /* Valid after finish(). Empty when the translation embedded no executor
   * owned pointer. A pointer that a cold MOV-wide stub materializes (a
   * translation large enough to put the literal pool outside imm19 reach)
   * records none: it spans instruction immediates, not one slot.
   */
  [[nodiscard]] std::span<const JitRelocation> relocations() const noexcept {
    return relocations_;
  }

  /* Valid after finish(): the words before the literal pool's padding and
   * data, which no branch reaches. */
  [[nodiscard]] std::size_t executable_words() const noexcept {
    return executable_words_;
  }

private:
  static constexpr std::size_t unbound =
      std::numeric_limits<std::size_t>::max();
  static constexpr std::size_t unbound_referenced = unbound - 1U;

  void patch(Label label, BranchKind kind, std::uint32_t instruction);
  /* Calls a jit_sme_transition.S routine, which preserves NZCV. */
  void call_transition(const void *routine);

  jit::CompileArena *arena_{};
  jit::ArenaVector<std::uint32_t> words_;
  jit::ArenaVector<std::size_t> labels_;
  jit::ArenaVector<Patch> patches_;
  jit::ArenaVector<StablePointerPatch> literal_patches_;
  jit::ArenaVector<JitRelocation> relocations_;
  std::size_t executable_words_{};
  std::size_t literal_range_words_{};
  bool valid_{true};
  std::uint8_t pool_padding_words_{};
  void *exit_context_{};
  ExitFlush exit_flush_{};
  void *flag_context_{};
  FlagClobber flag_clobber_{};
  std::uint8_t sme_host_mode_{};
  bool extended_frame_{};
  /* The one copy of the epilogue, once an exit has emitted it. */
  Label epilogue_label_{unbound};
  SharedFrame shared_frame_{SharedFrame::none};
};

[[nodiscard]] constexpr std::size_t
register_offset(unsigned reg, bool stack_pointer) noexcept {
  return reg == 31U && stack_pointer ? offsetof(CpuState, sp)
                                     : reg * sizeof(std::uint64_t);
}

} // namespace uml::cpu::arm64
