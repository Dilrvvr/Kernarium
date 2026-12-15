// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "cpu/arm64/detail/floating_compare.hpp"
#include "cpu/arm64/detail/instruction_primitives.hpp"
#include "cpu/arm64/detail/sme_decode.hpp"
#include "cpu/arm64/sme_profile.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <optional>

namespace uml::cpu::arm64::jit {

/* How much of the SME profile the JIT implements: all of it but the SME2
 * forms. The control core, the register-only forms and the SVE, SME1 and
 * SIMD&FP memory forms cover every row of the profile outside SME2, and
 * every instruction the JIT runs at SVCR 0 but AdvSIMD also runs in
 * streaming mode. SMSTART, SMSTOP, MRS and MSR
 * SVCR and TPIDR2_EL0 are base-space system instructions; the table rows
 * are those implements_sme_row() names, less the reserved words
 * sme_word_reserved() finds, and the SIMD&FP loads and stores those
 * decode_streaming_fp_memory() accepts. An SME2 form, every other SVE and
 * SME word and every AdvSIMD word in an SM=1 translation is the
 * illegal-instruction exit. */
inline constexpr SmeSupport sme_support = SmeSupport::complete;

namespace sme_forms {

/* A table form, named by a word that decodes to it, so a regenerated table
 * that renumbers its forms cannot misroute one. */
[[nodiscard]] constexpr std::uint16_t form_of(std::uint32_t word) noexcept {
  return detail::find_sme_encoding(word)->form;
}

inline constexpr std::uint16_t rdsvl = form_of(0x04bf'5800U);
inline constexpr std::uint16_t addsvl = form_of(0x0420'5800U);
inline constexpr std::uint16_t addspl = form_of(0x0460'5800U);
inline constexpr std::uint16_t ldr_za = form_of(0xe100'0000U);
inline constexpr std::uint16_t str_za = form_of(0xe120'0000U);
inline constexpr std::uint16_t ldr_zt0 = form_of(0xe11f'8000U);
inline constexpr std::uint16_t str_zt0 = form_of(0xe13f'8000U);
inline constexpr std::uint16_t zero_za = form_of(0xc008'0000U);
inline constexpr std::uint16_t zero_zt0 = form_of(0xc048'0001U);
/* Register-only forms with a rule of their own. */
inline constexpr std::uint16_t movprfx = form_of(0x0420'bc00U);
inline constexpr std::uint16_t movprfx_predicated = form_of(0x0410'2000U);
inline constexpr std::uint16_t ptest = form_of(0x2550'c000U);
/* CTERMEQ and CTERMNE, one form. */
inline constexpr std::uint16_t cterm = form_of(0x25a0'2000U);
/* The bitmask-immediate forms: ORR, EOR and AND (immediate) and DUPM. */
inline constexpr std::uint16_t orr_immediate = form_of(0x0500'0000U);
inline constexpr std::uint16_t eor_immediate = form_of(0x0540'0000U);
inline constexpr std::uint16_t and_immediate = form_of(0x0580'0000U);
inline constexpr std::uint16_t dupm = form_of(0x05c0'0000U);

} // namespace sme_forms

/* The control core's forms, which have emitters of their own; the form's
 * own mode checks (detail::sme_mode_permits) still apply. */
[[nodiscard]] constexpr bool implements_sme_form(std::uint16_t form) noexcept {
  using namespace sme_forms;
  return form == rdsvl || form == addsvl || form == addspl ||
         form == ldr_za || form == str_za || form == ldr_zt0 ||
         form == str_zt0 || form == zero_za || form == zero_zt0;
}

/* Whether the JIT runs a memory shape in streaming mode: every shape of
 * the SME1 profile but SME2's multi-vector and strided forms (S6b). LDR
 * and STR of ZA and ZT0 are the control core's forms, and the gather,
 * first-fault and non-fault shapes execute only outside streaming mode. */
[[nodiscard]] constexpr bool implements_sme_memory(
    const detail::SmeMemory &memory) noexcept {
  using Shape = detail::SmeMemoryShape;
  switch (memory.shape) {
  case Shape::contiguous:
    return memory.registers == 1U;
  case Shape::structure:
  case Shape::replicate:
  case Shape::replicate_quad:
  case Shape::fill_z:
  case Shape::fill_p:
  case Shape::za_slice:
  case Shape::prefetch:
    return true;
  case Shape::strided:
  case Shape::za_vector:
  case Shape::zt0:
  case Shape::gather:
  case Shape::gather_first_fault:
  case Shape::first_fault:
  case Shape::non_fault:
  case Shape::gather_prefetch:
    break;
  }
  return false;
}

/* Whether the JIT translates a row: the control core's forms, and every
 * register-only and memory row of the SME1 profile whose shape
 * implements_sme_memory() names. SME2's rows (S6b) are not yet
 * translated. */
[[nodiscard]] constexpr bool implements_sme_row(
    const detail::SmeEncoding &row) noexcept {
  if (implements_sme_form(row.form))
    return true;
  if ((row.requirement & detail::sme_feature_sme2) != 0U)
    return false;
  return row.memory == 0U ||
         implements_sme_memory(*detail::sme_encoding_memory_of(row));
}

/* A memory form's element size in bytes for one word: ST1B's and its
 * kin's is an instruction field. */
[[nodiscard]] constexpr unsigned sme_memory_element_bytes(
    const detail::SmeMemory &memory, std::uint32_t word) noexcept {
  const unsigned shift =
      memory.esize_shift.width != 0U
          ? detail::sme_segment_value(memory.esize_shift, word)
          : 0U;
  return (unsigned{memory.esize} << shift) / 8U;
}

/* A memory form's immediate, signed where the form's is. */
[[nodiscard]] constexpr std::int64_t sme_memory_immediate(
    const detail::SmeMemory &memory, std::uint32_t word) noexcept {
  std::uint64_t value = 0;
  unsigned width = 0;
  for (unsigned index = 0; index < memory.immediate_segment_count; ++index) {
    const auto &segment = memory.immediate[index];
    value = (value << segment.width) | detail::sme_segment_value(segment, word);
    width += segment.width;
  }
  if (memory.immediate_signed && width != 0U &&
      ((value >> (width - 1U)) & 1U) != 0U)
    value -= std::uint64_t{1} << width;
  return static_cast<std::int64_t>(value);
}

/* The bytes a memory form's access spans at an SVL, whichever elements are
 * active: the range the same-page check covers, and the unit of a "MUL VL"
 * immediate. Never more than 4 * SVL, below every guest page. */
[[nodiscard]] constexpr std::uint64_t sme_memory_span(
    const detail::SmeMemory &memory, std::uint32_t word,
    std::uint64_t svl) noexcept {
  using Shape = detail::SmeMemoryShape;
  switch (memory.shape) {
  case Shape::contiguous:
  case Shape::structure:
    return svl * memory.registers * (memory.msize / 8U) /
           sme_memory_element_bytes(memory, word);
  case Shape::replicate:
    return memory.msize / 8U;
  case Shape::replicate_quad:
    return 16;
  case Shape::fill_z:
  case Shape::za_slice:
    return svl;
  case Shape::fill_p:
    return svl / 8U;
  default:
    return 0;
  }
}

/* A memory form's offset from its base, for an index register's value. */
[[nodiscard]] constexpr std::uint64_t sme_memory_offset(
    const detail::SmeMemory &memory, std::uint32_t word, std::uint64_t svl,
    std::uint64_t index) noexcept {
  const auto immediate =
      static_cast<std::uint64_t>(sme_memory_immediate(memory, word));
  switch (memory.offset) {
  case detail::SmeAddressOffset::immediate_footprint:
    return immediate * sme_memory_span(memory, word, svl);
  case detail::SmeAddressOffset::register_element:
    return index * (memory.msize / 8U);
  case detail::SmeAddressOffset::immediate_element:
    return immediate * (memory.msize / 8U);
  case detail::SmeAddressOffset::immediate_16:
    return immediate * 16U;
  case detail::SmeAddressOffset::none:
  case detail::SmeAddressOffset::vector_index:
  case detail::SmeAddressOffset::register_byte:
    break;
  }
  return 0;
}

/* Whether a word of a row the JIT implements is nevertheless UNDEFINED: a
 * bitmask immediate (N:immr:imms, bits 17:5) DecodeBitMasks reserves. The
 * table's rows include those values, and the hardware would raise SIGILL
 * in the host on them, so they are the illegal exit. */
[[nodiscard]] constexpr bool sme_word_reserved(
    const detail::SmeEncoding &row, std::uint32_t word) noexcept {
  using namespace sme_forms;
  if (row.form != orr_immediate && row.form != eor_immediate &&
      row.form != and_immediate && row.form != dupm)
    return false;
  return !detail::decode_logical_immediate(true, (word >> 17) & 1U,
                                           (word >> 11) & 63U,
                                           (word >> 5) & 63U);
}

/* Whether an SVE row's words can raise a floating-point exception: the SVE
 * floating-point groups (bits 31:25 = 0110010). The other SVE words named
 * for floating point (FABS, FNEG, FCPY, FDUP) raise none, and ZA's
 * floating-point forms raise none either. */
[[nodiscard]] constexpr bool sve_raises_fp_exceptions(
    std::uint32_t word) noexcept {
  return (word & 0xfe00'0000U) == 0x6400'0000U;
}

/* Whether a row runs with the guest's NZCV in the host's and leaves its
 * result there: the forms that set flags write a predicate, apart from
 * PTEST and CTERMEQ/CTERMNE, which read them too. A predicate-writing form
 * that sets no flags leaves them as they were. */
[[nodiscard]] constexpr bool sme_row_uses_flags(
    const detail::SmeEncoding &row, bool predicate_destination) noexcept {
  using namespace sme_forms;
  return predicate_destination || row.form == ptest || row.form == cterm;
}

static_assert(sme_forms::ldr_za != sme_forms::str_za);
static_assert(sme_forms::ldr_zt0 != sme_forms::zero_zt0);
static_assert(sme_forms::cterm == sme_forms::form_of(0x25a0'2010U));
/* How a SIMD&FP load or store forms its address. */
enum class FpMemoryMode : std::uint8_t {
  offset,
  pre_index,
  post_index,
  literal,
  register_offset,
};

/* A SIMD&FP load or store, decoded. `immediate` is the byte offset from
 * the base (for a literal, from the instruction); a register offset adds
 * Rm extended by `option` (UXTW, LSL, SXTW or SXTX) and shifted left by
 * `shift`. */
struct FpMemory final {
  FpMemoryMode mode;
  bool load;
  bool nontemporal;
  std::uint8_t bytes;
  std::uint8_t registers;
  std::uint8_t transfer;
  std::uint8_t transfer2;
  std::uint8_t base;
  std::uint8_t index;
  std::uint8_t option;
  std::uint8_t shift;
  std::int64_t immediate;
};

/*
 * The SIMD&FP loads and stores a streaming translation runs: LDR and STR
 * (unsigned offset, pre- and post-index, register offset), LDUR, STUR,
 * LDP, STP (offset, pre- and post-index), LDNP, STNP and LDR (literal),
 * of B to Q registers. Nothing else: an unallocated size, opc or option,
 * LDTR's unprivileged slot, a load pair naming one register twice
 * (CONSTRAINED UNPREDICTABLE, made UNDEFINED as the base decoder makes
 * it), and the FEAT_LSUI and FEAT_LSFE forms the virtual CPU lacks.
 */
[[nodiscard]] constexpr std::optional<FpMemory>
decode_streaming_fp_memory(std::uint32_t word) noexcept {
  if ((word & 0x0400'0000U) == 0U)
    return std::nullopt;
  FpMemory memory{};
  memory.transfer = static_cast<std::uint8_t>(word & 31U);
  memory.base = static_cast<std::uint8_t>((word >> 5) & 31U);
  memory.registers = 1;
  memory.load = true;
  if ((word & 0x3b00'0000U) == 0x1800'0000U) {
    /* LDR (literal): S, D or Q. */
    const unsigned opc = word >> 30;
    if (opc == 3U)
      return std::nullopt;
    memory.mode = FpMemoryMode::literal;
    memory.bytes = static_cast<std::uint8_t>(4U << opc);
    memory.immediate = detail::sign_extend((word >> 5) & 0x7'ffffU, 19) * 4;
    return memory;
  }
  if ((word & 0x3a00'0000U) == 0x2800'0000U) {
    /* LDP, STP, LDNP and STNP: S, D or Q (opc 3 is FEAT_LSUI's). */
    const unsigned opc = word >> 30;
    if (opc == 3U)
      return std::nullopt;
    memory.bytes = static_cast<std::uint8_t>(4U << opc);
    memory.registers = 2;
    memory.transfer2 = static_cast<std::uint8_t>((word >> 10) & 31U);
    memory.load = (word & 0x0040'0000U) != 0U;
    if (memory.load && memory.transfer == memory.transfer2)
      return std::nullopt;
    constexpr FpMemoryMode modes[] = {
        FpMemoryMode::offset, FpMemoryMode::post_index, FpMemoryMode::offset,
        FpMemoryMode::pre_index};
    memory.mode = modes[(word >> 23) & 3U];
    memory.nontemporal = ((word >> 23) & 3U) == 0U;
    memory.immediate =
        detail::sign_extend((word >> 15) & 0x7fU, 7) * memory.bytes;
    return memory;
  }
  /* The single-register forms: size:opc names B, H, S, D or Q. */
  const unsigned size = word >> 30;
  const unsigned opc = (word >> 22) & 3U;
  if (opc >= 2U && size != 0U)
    return std::nullopt;
  memory.bytes = static_cast<std::uint8_t>(opc >= 2U ? 16U : 1U << size);
  memory.load = (opc & 1U) != 0U;
  if ((word & 0x3b00'0000U) == 0x3900'0000U) {
    memory.mode = FpMemoryMode::offset;
    memory.immediate =
        static_cast<std::int64_t>((word >> 10) & 0xfffU) * memory.bytes;
    return memory;
  }
  if ((word & 0x3b20'0000U) == 0x3800'0000U) {
    constexpr FpMemoryMode modes[] = {
        FpMemoryMode::offset, FpMemoryMode::post_index, FpMemoryMode::offset,
        FpMemoryMode::pre_index};
    const unsigned mode = (word >> 10) & 3U;
    if (mode == 2U)
      return std::nullopt;
    memory.mode = modes[mode];
    memory.immediate = detail::sign_extend((word >> 12) & 0x1ffU, 9);
    return memory;
  }
  if ((word & 0x3b20'4c00U) == 0x3820'4800U) {
    memory.mode = FpMemoryMode::register_offset;
    memory.index = static_cast<std::uint8_t>((word >> 16) & 31U);
    memory.option = static_cast<std::uint8_t>((word >> 13) & 7U);
    if ((word & 0x1000U) != 0U)
      memory.shift = static_cast<std::uint8_t>(std::countr_zero(
          static_cast<unsigned>(memory.bytes)));
    return memory;
  }
  return std::nullopt;
}

static_assert(sme_forms::movprfx != sme_forms::movprfx_predicated);
/* ldp q0, q1, [x2]; ldr q0, [x2, w3, sxtw #4]; ldur q0, [x2, #-1];
 * ldr q0, #8; and FEAT_LSUI's ldtp q0, q1, [x2] and FEAT_LSFE's
 * ldfadd h0, h1, [x2], which the virtual CPU lacks. */
static_assert(decode_streaming_fp_memory(0xad40'0440U)->bytes == 16U);
static_assert(decode_streaming_fp_memory(0x3ce3'd840U)->shift == 4U);
static_assert(decode_streaming_fp_memory(0x3cdf'f040U)->immediate == -1);
static_assert(decode_streaming_fp_memory(0x9c00'0040U)->immediate == 8);
static_assert(!decode_streaming_fp_memory(0xed40'0440U));
static_assert(!decode_streaming_fp_memory(0x7c20'0041U));
/* No SVE or SME word (bit 27 clear), such as ld1w {z4.s}, p1/z, [x2]. */
static_assert(!decode_streaming_fp_memory(0xa540'a444U));
/* LD3H {Z0.H-Z2.H}, P0/Z, [X0, #-9, MUL VL] at SVL 64: 3 * 64 bytes back
 * for each MUL VL; LD1SB {Z0.D}, P0/Z, [X0, #1, MUL VL]: 8 bytes. */
static_assert(sme_memory_span(*detail::sme_encoding_memory_of(
                                  *detail::find_sme_encoding(0xa4cd'e000U)),
                              0xa4cd'e000U, 64) == 192U);
static_assert(sme_memory_offset(*detail::sme_encoding_memory_of(
                                    *detail::find_sme_encoding(0xa4cd'e000U)),
                                0xa4cd'e000U, 64, 0) ==
              static_cast<std::uint64_t>(-576));
static_assert(sme_memory_span(*detail::sme_encoding_memory_of(
                                  *detail::find_sme_encoding(0xa581'a000U)),
                              0xa581'a000U, 64) == 8U);
/* ORR Z0.S, Z0.S, #1 and the reserved N=0, imms=111111 of each form. */
static_assert(!sme_word_reserved(*detail::find_sme_encoding(0x0500'0000U),
                                 0x0500'0000U));
static_assert(sme_word_reserved(*detail::find_sme_encoding(0x0500'07e0U),
                                0x0500'07e0U));
static_assert(sme_word_reserved(*detail::find_sme_encoding(0x05c0'07e0U),
                                0x05c0'07e0U));

/* An FP&SIMD data-processing word, or a load or store of SIMD&FP
 * registers (load/store class with V set). */
[[nodiscard]] constexpr bool fp_simd_word(std::uint32_t instruction) noexcept {
  return detail::floating_or_vector_primary_class(instruction) ||
         (instruction & 0x0e00'0000U) == 0x0c00'0000U;
}

static_assert(fp_simd_word(0x4ea1'1c20U));  // mov v0.16b, v1.16b
static_assert(fp_simd_word(0x1e60'4020U));  // fmov d0, d1
static_assert(fp_simd_word(0x3dc0'0020U));  // ldr q0, [x1]
static_assert(fp_simd_word(0xad40'0440U));  // ldp q0, q1, [x2]
static_assert(fp_simd_word(0x4c40'7020U));  // ld1 {v0.16b}, [x1]
static_assert(!fp_simd_word(0xf940'0020U)); // ldr x0, [x1]
static_assert(!fp_simd_word(0xd53b'4400U)); // mrs x0, fpcr

[[nodiscard]] constexpr bool sme_operand_single_field(const detail::SmeOperand &operand,
                                       unsigned width) noexcept {
  return operand.segment_count == 1U && operand.segments[0].field &&
         operand.segments[0].width == width;
}

/* A register-only word an SM=1 translation runs natively: the
 * guest word with its general-register fields re-encoded to host
 * registers, and the entry and lowering requirements. */
struct StreamingWord final {
  struct Gpr final {
    std::uint8_t low;
    std::uint8_t guest;
    bool stack_pointer;
    bool destination;
  };
  enum class Saved : std::uint8_t { none, z, p };
  std::uint32_t word{};
  std::array<Gpr, 3> gprs{};
  std::uint8_t gpr_count{};
  /* A ZA slice index Wv, one of W12-W15, which runs as W12. */
  bool slice{};
  std::uint8_t slice_low{};
  std::uint8_t slice_width{};
  std::uint8_t slice_guest{};
  bool reads_flags{};
  bool writes_flags{};
  /* It can raise floating-point exceptions; a rerun needs `saved`. */
  bool raises{};
  Saved saved{Saved::none};
  std::uint8_t saved_register{};
};

[[nodiscard]] inline std::optional<StreamingWord>
plan_sme_row(const detail::SmeEncoding &row,
                          std::uint32_t instruction) {
  using Saved = StreamingWord::Saved;
  if (jit::sme_word_reserved(row, instruction))
    return std::nullopt;
  StreamingWord plan{.word = instruction};
  const auto *operands = detail::sme_encoding_operands_of(row);
  unsigned destinations = 0;
  std::optional<detail::SmeOperandKind> destination_kind;
  unsigned destination = 0;
  unsigned destination_count = 1;
  /* Bit p set: P_p is a source. */
  unsigned predicate_sources = 0;
  for (unsigned index = 0; index < row.operand_count; ++index) {
    const auto &operand = operands[index];
    const auto number = detail::sme_operand_number(operand, instruction);
    const bool at_zero = std::any_of(
        operand.segments.begin(),
        operand.segments.begin() + operand.segment_count,
        [](const detail::SmeSegment &segment) {
          return segment.field && segment.low == 0U;
        });
    switch (operand.kind) {
    case detail::SmeOperandKind::za_tile:
      continue;
    case detail::SmeOperandKind::gpr:
    case detail::SmeOperandKind::gpr_or_sp:
      /* A re-encoded field must stay inside the row: the row may fix no
       * bit of it. */
      if (sme_operand_single_field(operand, 5)) {
        if (plan.gpr_count == plan.gprs.size() ||
            ((row.mask >> operand.segments[0].low) & 31U) != 0U)
          return std::nullopt;
        destinations += at_zero ? 1U : 0U;
        plan.gprs[plan.gpr_count++] = {
            .low = operand.segments[0].low,
            .guest = static_cast<std::uint8_t>(number),
            .stack_pointer =
                operand.kind == detail::SmeOperandKind::gpr_or_sp,
            .destination = at_zero,
        };
        continue;
      }
      /* A slice index: a constant prefix and a field, naming W12-W15 in
       * the SME1 forms, which run with the index in W12. */
      if (operand.segment_count == 2U && !operand.segments[0].field &&
          operand.segments[1].field && !plan.slice) {
        const unsigned width = operand.segments[1].width;
        if ((12U >> width) != operand.segments[0].constant ||
            (12U & ((1U << width) - 1U)) != 0U ||
            ((row.mask >> operand.segments[1].low) &
             ((1U << width) - 1U)) != 0U)
          return std::nullopt;
        plan.slice = true;
        plan.slice_low = operand.segments[1].low;
        plan.slice_width = static_cast<std::uint8_t>(width);
        plan.slice_guest = static_cast<std::uint8_t>(number);
        continue;
      }
      return std::nullopt;
    case detail::SmeOperandKind::z:
    case detail::SmeOperandKind::v:
    case detail::SmeOperandKind::p:
      if (at_zero) {
        ++destinations;
        destination_kind = operand.kind;
        destination = number;
        destination_count = operand.count;
      } else if (operand.kind == detail::SmeOperandKind::p) {
        for (unsigned reg = 0; reg < operand.count; ++reg)
          predicate_sources |= 1U << ((number + reg * operand.stride) & 15U);
      }
      continue;
    }
  }
  if (destinations > 1U)
    return std::nullopt;
  const bool predicate_destination =
      destination_kind == detail::SmeOperandKind::p;
  plan.reads_flags = plan.writes_flags =
      jit::sme_row_uses_flags(row, predicate_destination);
  plan.raises = (row.form & detail::sme_form_sme_section) == 0U &&
                jit::sve_raises_fp_exceptions(instruction);
  if (plan.raises && destination_kind) {
    /* A rerun must see the sources the first run saw: a Z destination is
     * read by every merging and destructive form, a P destination only
     * when it is also a source. */
    if (destination_count != 1U)
      return std::nullopt;
    if (!predicate_destination)
      plan.saved = Saved::z;
    else if ((predicate_sources & (1U << destination)) != 0U)
      plan.saved = Saved::p;
    plan.saved_register = static_cast<std::uint8_t>(destination);
  }
  return plan;
}

[[nodiscard]] inline std::optional<StreamingWord>
plan_streaming_fp_simd(std::uint32_t instruction) {
  /* The SIMD&FP loads and stores wait for the memory forms. */
  if (detail::classify_fp_simd_streaming(instruction) !=
          detail::FpSimdStreaming::fp ||
      !detail::floating_or_vector_primary_class(instruction))
    return std::nullopt;
  StreamingWord plan{.word = instruction};
  /* Which way a general register goes, if one does: Rd or Rn, where 31
   * is the zero register. */
  enum class General { none, destination, source };
  auto general = General::none;
  bool vector_destination = true;
  plan.raises = true;
  if ((instruction & 0x9fe0'8400U) == 0x0e00'0400U) {
    /* SMOV and UMOV of element 0. */
    general = General::destination;
    plan.raises = false;
  } else if ((instruction & 0x5f00'0000U) == 0x1e00'0000U) {
    /* Scalar floating point and conversions (floatdp3 has bit 24). */
    const unsigned opcode = (instruction >> 16) & 7U;
    if ((instruction & 0x0020'0000U) == 0U) {
      /* Fixed-point conversion: SCVTF and UCVTF read Rn. */
      general = opcode == 2U || opcode == 3U ? General::source
                                             : General::destination;
    } else {
      switch ((instruction >> 10) & 3U) {
      case 1: // conditional compare
        vector_destination = false;
        plan.reads_flags = plan.writes_flags = true;
        break;
      case 2: // two sources
        break;
      case 3: // conditional select
        plan.reads_flags = true;
        plan.raises = false;
        break;
      default:
        if ((instruction & 0x1c00U) == 0x1000U) {
          plan.raises = false; // FMOV (scalar, immediate)
        } else if ((instruction & 0x3c00U) == 0x2000U) {
          vector_destination = false; // compare
          plan.writes_flags = true;
          plan.word = detail::canonical_floating_compare(instruction);
        } else if ((instruction & 0x7c00U) == 0x4000U) {
          /* One source: FMOV, FABS and FNEG raise nothing. */
          plan.raises = ((instruction >> 15) & 63U) > 2U;
        } else if ((instruction & 0xfc00U) == 0U) {
          /* Integer conversion; FMOV (general) raises nothing. */
          general = opcode == 2U || opcode == 3U || opcode == 7U
                        ? General::source
                        : General::destination;
          plan.raises = opcode < 6U;
        } else {
          return std::nullopt;
        }
      }
    }
  }
  if (general == General::destination) {
    plan.gprs[plan.gpr_count++] = {.low = 0,
                                   .guest = static_cast<std::uint8_t>(
                                       instruction & 31U),
                                   .stack_pointer = false,
                                   .destination = true};
    vector_destination = false;
  } else if (general == General::source) {
    plan.gprs[plan.gpr_count++] = {.low = 5,
                                   .guest = static_cast<std::uint8_t>(
                                       (instruction >> 5) & 31U),
                                   .stack_pointer = false,
                                   .destination = false};
  }
  /* A rerun must see the sources the first run saw: save the destination
   * when one of the register fields it can read names it (the fields at
   * 5, 16 and 10; in a form where one is not a register, at worst an
   * unneeded save). */
  const unsigned destination = instruction & 31U;
  if (plan.raises && vector_destination && general == General::none &&
      (destination == ((instruction >> 5) & 31U) ||
       destination == ((instruction >> 16) & 31U) ||
       destination == ((instruction >> 10) & 31U))) {
    plan.saved = StreamingWord::Saved::z;
    plan.saved_register = static_cast<std::uint8_t>(destination);
  }
  return plan;
}

/* Keep MOVPRFX adjacent to its native consumer even when a lowering
 * inserts instructions around the next guest word. */
[[nodiscard]] constexpr std::array<std::uint32_t, 2>
streaming_movprfx(std::uint32_t word, bool predicated) noexcept {
  const unsigned destination = word & 31U;
  const unsigned source = (word >> 5) & 31U;
  if (!predicated)
    return {0x0460'3000U | (source << 16) | (source << 5) | destination, 0};
  const unsigned size = (word >> 22) & 3U;
  const unsigned governing = (word >> 10) & 7U;
  if ((word & 0x0001'0000U) != 0U)
    return {0x0520'c000U | (size << 22) | (destination << 16) |
            (governing << 10) | (source << 5) | destination, 0};
  const unsigned shift_size = 1U << size;
  return {word, 0x0403'8000U | ((shift_size >> 2) << 22) |
                (governing << 10) | ((shift_size & 3U) << 8) | destination};
}

} // namespace uml::cpu::arm64::jit
