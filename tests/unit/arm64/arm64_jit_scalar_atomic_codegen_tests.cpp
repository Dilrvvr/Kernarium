// SPDX-License-Identifier: GPL-2.0-or-later
#include "jit_test_support.hpp"
#include "platform/apple/host_features.hpp"
#include "cpu/arm64/jit/jit_emitter.hpp"
#include "cpu/arm64/jit/jit_semantic_memory.hpp"
#include "cpu/arm64/jit/jit_test_api.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <span>

using uml::emulator::tests::require;

namespace {

namespace jit_test = uml::cpu::arm64::jit::testing;

constexpr std::uint64_t code_base = 0x5c10'0000;
constexpr std::uint32_t system_call = 0xd400'0001U;
constexpr std::uint32_t register_mask =
    (31U << 16U) | (31U << 5U) | 31U;

[[nodiscard]] constexpr std::uint32_t
atomic(unsigned size, bool acquire, bool release, unsigned operation,
       unsigned base, unsigned source, unsigned destination) noexcept {
  const bool swap = operation == 8U;
  return 0x3820'0000U | ((size & 3U) << 30U) |
         (static_cast<unsigned>(acquire) << 23U) |
         (static_cast<unsigned>(release) << 22U) |
         ((source & 31U) << 16U) |
         (static_cast<unsigned>(swap) << 15U) |
         ((swap ? 0U : operation & 7U) << 12U) |
         ((base & 31U) << 5U) | (destination & 31U);
}

[[nodiscard]] constexpr std::uint32_t
compare_swap(unsigned size, bool acquire, bool release, unsigned base,
             unsigned compare, unsigned replacement) noexcept {
  return 0x08a0'0000U | ((size & 3U) << 30U) |
         (static_cast<unsigned>(acquire) << 22U) |
         ((compare & 31U) << 16U) |
         (static_cast<unsigned>(release) << 15U) |
         (31U << 10U) | ((base & 31U) << 5U) |
         (replacement & 31U);
}

/* STLR, LDAR and LDAPR have no offset; the unscaled forms carry a signed nine
 * bits, 0 STLUR, 1 LDAPUR, 2 and 3 the sign-extending LDAPUR. */
[[nodiscard]] constexpr std::uint32_t
ordered(std::uint32_t form, unsigned size, unsigned base,
        unsigned transfer) noexcept {
  return form | ((size & 3U) << 30U) | ((base & 31U) << 5U) |
         (transfer & 31U);
}

constexpr std::uint32_t stlr_form = 0x089f'fc00U;
constexpr std::uint32_t ldar_form = 0x08df'fc00U;
constexpr std::uint32_t ldapr_form = 0x38bf'c000U;

[[nodiscard]] constexpr std::uint32_t
ordered_unscaled(unsigned operation, unsigned size, int offset,
                 unsigned base, unsigned transfer) noexcept {
  return 0x1900'0000U | (operation << 22U) |
         (static_cast<std::uint32_t>(offset & 0x1ff) << 12U) |
         ordered(0U, size, base, transfer);
}

[[nodiscard]] std::span<const std::uint32_t>
hot(const jit_test::CompiledCode &compiled) {
  require(compiled.hot_words <= compiled.words.size());
  return {compiled.words.data(), compiled.hot_words};
}

[[nodiscard]] bool contains_exclusive_helper(
    std::span<const std::uint32_t> words) noexcept {
  const auto address = ::uml::cpu::arm64::callable_address(
      reinterpret_cast<const void *>(
          &::uml::cpu::arm64::uml_arm64_jit_execute_exclusive));
  const auto low = static_cast<std::uint32_t>(address);
  const auto high = static_cast<std::uint32_t>(address >> 32U);
  for (std::size_t index = 0; index + 1U < words.size(); ++index) {
    if (words[index] == low && words[index + 1U] == high)
      return true;
  }
  return false;
}

void require_one_native_operation(std::uint32_t guest,
                                  std::uint64_t pc) {
  const std::array program{guest, system_call};
  const auto compiled = jit_test::compile_block(pc, program);
  if (compiled.guest_instructions != program.size()) {
    std::fprintf(
        stderr,
        "scalar atomic codegen guest=%#010x pc=%#llx "
        "guest-instructions=%zu hot-words=%zu total-words=%zu illegal=%u\n",
        guest, static_cast<unsigned long long>(pc),
        compiled.guest_instructions, compiled.hot_words,
        compiled.words.size(), static_cast<unsigned>(compiled.guest_illegal));
  }
  require(!compiled.guest_illegal);
  require(compiled.guest_instructions == program.size());
  require(compiled.link_target_safe);
  require((compiled.direct_memory_write_mask & 1U) != 0U);
  require(!contains_exclusive_helper(compiled.words));

  unsigned matches = 0;
  for (const auto word : hot(compiled)) {
    if ((word & ~register_mask) != (guest & ~register_mask))
      continue;
    require(((word >> 5U) & 31U) == 8U);
    ++matches;
  }
  require(matches == 1U);
}

/* The host copy of an ordered access keeps its opcode, so the release and
 * acquire ordering survive, and renames only Rn (to the translated address in
 * x8), Rt and an unscaled form's offset (added before the translation). */
void require_native_ordered(std::uint32_t guest, bool store,
                            bool unscaled, std::uint64_t pc) {
  const std::array program{guest, system_call};
  const auto compiled = jit_test::compile_block(pc, program);
  require(!compiled.guest_illegal);
  require(compiled.guest_instructions == program.size());
  require(compiled.link_target_safe);
  require(((compiled.direct_memory_write_mask & 1U) != 0U) == store);
  require(!contains_exclusive_helper(compiled.words));

  const std::uint32_t renamed =
      register_mask | (unscaled ? 0x1ffU << 12U : 0U);
  unsigned matches = 0;
  for (const auto word : hot(compiled)) {
    if ((word & ~renamed) != (guest & ~renamed))
      continue;
    require(((word >> 5U) & 31U) == 8U);
    if (unscaled)
      require(((word >> 12U) & 0x1ffU) == 0U);
    ++matches;
  }
  require(matches == 1U);
}

void every_ordered_form_keeps_its_host_opcode() {
  std::uint64_t pc = code_base + 0x20'0000U;
  for (const unsigned base : {5U, 31U})
    for (unsigned size = 0; size < 4U; ++size) {
      const auto next = [&pc] { return pc += 0x1000U; };
      require_native_ordered(ordered(stlr_form, size, base, 3U), true,
                             false, next());
      require_native_ordered(ordered(ldar_form, size, base, 4U), false,
                             false, next());
      require_native_ordered(ordered(ldapr_form, size, base, 4U), false,
                             false, next());
      require_native_ordered(ordered_unscaled(0U, size, -8, base, 3U), true,
                             true, next());
      require_native_ordered(ordered_unscaled(1U, size, 8, base, 4U), false,
                             true, next());
      if (size < 3U)
        require_native_ordered(ordered_unscaled(2U, size, -1, base, 4U),
                               false, true, next());
      if (size < 2U)
        require_native_ordered(ordered_unscaled(3U, size, 1, base, 4U),
                               false, true, next());
    }
}

void semantic_exclusive_load_calls_exclusive_helper() {
  constexpr std::uint32_t guest = 0xc85f'7c08U; // ldxr x8, [x0]
  const std::array program{guest, system_call};
  const auto compiled =
      jit_test::compile_block(code_base + 0x20'0000U, program);
  require(!compiled.guest_illegal);
  require(compiled.guest_instructions == 1U);
  require(compiled.direct_memory_write_mask == 0U);
  require(contains_exclusive_helper(compiled.words));
}

void every_scalar_rmw_variant_is_native() {
  std::uint64_t pc = code_base;
  for (unsigned size = 0; size < 4U; ++size)
    for (unsigned ordering = 0; ordering < 4U; ++ordering)
      for (unsigned operation = 0; operation < 9U; ++operation) {
        require_one_native_operation(
            atomic(size, (ordering & 2U) != 0U,
                   (ordering & 1U) != 0U, operation, 5U, 6U, 7U),
            pc);
        pc += 0x1000U;
      }

  require_one_native_operation(
      atomic(3U, true, true, 0U, 31U, 9U, 9U), pc);
  require_one_native_operation(
      atomic(2U, true, false, 8U, 5U, 31U, 31U), pc + 0x1000U);
}

void every_scalar_compare_swap_variant_is_native() {
  std::uint64_t pc = code_base + 0x10'0000U;
  for (unsigned size = 0; size < 4U; ++size)
    for (unsigned ordering = 0; ordering < 4U; ++ordering) {
      require_one_native_operation(
          compare_swap(size, (ordering & 2U) != 0U,
                       (ordering & 1U) != 0U, 5U, 6U, 7U),
          pc);
      pc += 0x1000U;
    }

  require_one_native_operation(
      compare_swap(3U, true, true, 31U, 9U, 9U), pc);
  require_one_native_operation(
      compare_swap(2U, true, false, 5U, 31U, 31U), pc + 0x1000U);
}

} // namespace

int main() {
  const auto &host = ::uml::platform::apple::probed_host_capabilities();
  if (host.has(::uml::cpu::ArmFeature::lrcpc2))
    every_ordered_form_keeps_its_host_opcode();
  if (!host.has(::uml::cpu::ArmFeature::lse)) {
    std::puts("arm64-jit-scalar-atomic-codegen: skipped (host feature)");
    return 0;
  }
  every_scalar_rmw_variant_is_native();
  every_scalar_compare_swap_variant_is_native();
  semantic_exclusive_load_calls_exclusive_helper();
  std::puts("arm64-jit-scalar-atomic-codegen: passed");
  return 0;
}
