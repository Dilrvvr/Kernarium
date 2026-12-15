// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "arm64_jit_v2_exit_test_support.hpp"
#include "arm64_sm0_vector_length_support.hpp"
#include "require.hpp"
#include "cpu/arm64/detail/sme_decode.hpp"
#include "cpu/arm64/jit/jit_sme_support.hpp"
#include "cpu/arm64/jit/v2/v2_compiler.hpp"
#include "cpu/arm64/sme_profile.hpp"
#include "cpu/host_capabilities.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace uml::emulator::tests::sme_translation_test {

namespace arm64 = uml::cpu::arm64;
namespace v2 = arm64::jit::v2;
using uml::testing::require;

inline constexpr std::uint32_t system_call = 0xd400'0001U;
inline constexpr std::uint32_t add_x0_one = 0x9100'0400U;

struct Witness final {
  std::string id;
  std::string section;
  std::string form;
  std::uint32_t word{};
};

[[nodiscard]] inline std::vector<Witness>
witnesses(const std::filesystem::path &bindings) {
  std::ifstream table{bindings};
  require(static_cast<bool>(table));
  std::vector<Witness> result;
  std::string line;
  std::getline(table, line); // header
  while (std::getline(table, line)) {
    std::istringstream fields{line};
    std::array<std::string, 6> column;
    for (auto &field : column)
      require(static_cast<bool>(std::getline(fields, field, '\t')));
    result.push_back({column[0], column[1], column[2],
                      static_cast<std::uint32_t>(
                          std::stoul(column[5], nullptr, 16))});
  }
  require(result.size() > 2000U);
  return result;
}

/* The host's own profile with the SME2 (or SME1-only) profile at `svl`,
 * or without SME at svl 0, and without FEAT_CSSC, so CNT takes its
 * fallback as on the M4. It carries no SVE token, as no virtual CPU does. */
[[nodiscard]] inline uml::cpu::HostCapabilities sme_host(unsigned svl,
                                                         bool sme2 = true) {
  auto host = ::uml::platform::without_sve(uml::cpu::host_capabilities());
  for (const auto feature :
       {uml::cpu::ArmFeature::sme, uml::cpu::ArmFeature::sme2,
        uml::cpu::ArmFeature::sme_f64f64, uml::cpu::ArmFeature::sme_i16i64})
    host.supported.set(static_cast<std::size_t>(feature), svl != 0U);
  if (!sme2)
    host.supported.reset(static_cast<std::size_t>(uml::cpu::ArmFeature::sme2));
  host.supported.reset(static_cast<std::size_t>(uml::cpu::ArmFeature::cssc));
  host.cssc = false;
  host.sme_svl_bytes = static_cast<std::uint16_t>(svl);
  return host;
}

/* An FP&SIMD data-processing word, or a load or store of SIMD&FP
 * registers. */
[[nodiscard]] constexpr bool fp_simd_word(std::uint32_t word) noexcept {
  const auto op0 = (word >> 25U) & 15U;
  return op0 == 7U || op0 == 15U || (word & 0x0e00'0000U) == 0x0c00'0000U;
}

[[nodiscard]] constexpr bool streaming_fp(std::uint32_t word) noexcept {
  return arm64::detail::classify_fp_simd_streaming(word) ==
         arm64::detail::FpSimdStreaming::fp;
}

[[nodiscard]] inline bool streaming_word_runs(std::uint32_t word,
                                               std::uint8_t mode) {
  const auto &host = uml::cpu::host_capabilities();
  const auto *row = arm64::detail::decode_sme(
      word, arm64::implemented_sme_features(host), host.sme_svl_bytes);
  return row != nullptr &&
         arm64::detail::sme_mode_permits(*row, (mode & arm64::svcr_sm) != 0U,
                                         (mode & arm64::svcr_za) != 0U);
}

inline const std::vector<std::vector<std::uint32_t>> &streaming_sequences() {
  /* Sequences the compiler lowers as one unit: FEAT_MOPS prologue, main
   * and epilogue triples, exclusive pairs, unsigned-offset runs and CNT. */
  static const std::vector<std::vector<std::uint32_t>> sequences{
      {0x1901'0440U, 0x1941'0440U, 0x1981'0440U, system_call}, // cpyfp/m/e
      {0x1d01'0440U, 0x1d41'0440U, 0x1d81'0440U, system_call}, // cpyp/m/e
      {0x19c2'0420U, 0x19c2'4420U, 0x19c2'8420U, system_call}, // setp/m/e
      {0xc85f'7c20U, 0xc802'7c20U, system_call},               // ldxr/stxr
      {0xf940'0020U, 0xf940'0421U, 0xf940'0822U, system_call}, // ldr run
      {0xf900'03e0U, 0xf900'07e1U, system_call},               // str sp run
      {0x3dc0'0020U, 0x3dc0'0421U, system_call},               // ldr q run
      {0xdac0'1c20U, 0x5ac0'1c20U, system_call},               // cnt x, w
      {0xd51b'4421U, 0xd53b'4422U, system_call},               // fpsr
      {0xd51b'4401U, 0xd53b'4402U, system_call},               // fpcr
  };
  return sequences;
}

[[nodiscard]] inline bool is_movprfx(std::uint32_t word) {
  const auto *row = arm64::detail::find_sme_encoding(word);
  return row && (row->form == arm64::jit::sme_forms::movprfx ||
                 row->form == arm64::jit::sme_forms::movprfx_predicated);
}

inline void scan_v2_streaming_units(const std::filesystem::path &bindings) {
  const auto host = sme_host(64);
  const uml::cpu::HostCapabilitiesScope scope{host};
  std::size_t units = 0;
  std::size_t prefixes = 0;
  const auto check = [&](std::span<const std::uint32_t> remaining,
                         std::string_view label) {
    for (std::uint8_t mode = 0; mode <= arm64::svcr_mask; ++mode) {
      const bool streaming = (mode & arm64::svcr_sm) != 0U;
      for (const auto shape : {v2::UnitMode::linked, v2::UnitMode::unlinked,
                               v2::UnitMode::tracked}) {
        auto pc = std::uint64_t{0x4f00'0000};
        auto guest = remaining;
        while (!guest.empty()) {
          const auto length =
              v2::unit_length(guest, shape == v2::UnitMode::tracked, mode);
          require(length > 0 && length <= guest.size());
          v2::UnitBuilder unit{pc, length, false, shape};
          v2::lower_unit(unit, guest.first(length), mode);
          require(unit.ok());
          const auto words = unit.words();
          for (std::size_t at = 0; at < words.size(); ++at) {
            const auto word = words[at];
            const auto permitted = arm64::detail::sme_encoding_space(word)
                ? streaming && streaming_word_runs(word, mode)
                : !streaming || !fp_simd_word(word) || streaming_fp(word);
            if (!permitted) {
              std::fprintf(stderr, "%.*s mode %u emits %08x at word %zu\n",
                           static_cast<int>(label.size()), label.data(),
                           mode, word, at);
              require(false, "v2 unit emitted a forbidden streaming word");
            }
            if (streaming && is_movprfx(word)) {
              require(at + 1U < words.size() &&
                          arm64::detail::sme_encoding_space(words[at + 1U]) &&
                          !is_movprfx(words[at + 1U]),
                      "v2 MOVPRFX lost its adjacent prefixed operation");
              const auto *form = arm64::detail::find_sme_encoding(word);
              const auto operands =
                  form->form == arm64::jit::sme_forms::movprfx_predicated
                      ? 0x1c1fU : 0x1fU; // Pg and Zd, or just Zd
              require(((word ^ words[at + 1U]) & operands) == 0U,
                      "v2 MOVPRFX and its consumer use different operands");
              ++prefixes;
            }
          }
          ++units;
          guest = guest.subspan(length);
          pc += 4U * length;
        }
      }
    }
  };
  for (const auto &witness : witnesses(bindings)) {
    const std::array alone{witness.word, system_call};
    const std::array after{add_x0_one, witness.word, system_call};
    check(alone, witness.id);
    check(after, witness.id);
  }
  for (const auto &sequence : streaming_sequences())
    check(sequence, "sequence");
  std::fprintf(stderr, "checked %zu v2 units and %zu MOVPRFX pairs\n",
               units, prefixes);
  require(units > 70'000U && prefixes != 0U);
}

inline void check_streaming_memory_operands(const auto &row,
                                            std::uint32_t word, bool decodes,
                                            std::uint64_t &state) {
  for (int sample = 0; sample < 256; ++sample) {
    state = state * 6364136223846793005ULL + 1442695040888963407ULL;
    const auto other =
        row.value | (static_cast<std::uint32_t>(state >> 32) & ~row.mask);
    if (streaming_fp(other) == row.advsimd)
      continue;
    const auto decoded = arm64::jit::decode_streaming_fp_memory(other);
    const bool same_pair = decoded && decoded->registers == 2U &&
                           decoded->transfer == decoded->transfer2;
    const bool pair_load_same =
        !decoded && ((other >> 10) & 31U) == (other & 31U) &&
        (other & 0x3a40'0000U) == 0x2840'0000U;
    if (decoded.has_value() != decodes && !pair_load_same) {
      std::fprintf(stderr, "FP&SIMD class %u: %08x decodes %d, %08x "
                   "decodes %d\n", row.form, word, decodes, other,
                   decoded.has_value());
      require(false,
              "streaming FP memory operand variation changed class disposition");
    }
    require(!same_pair || !decoded->load);
  }
}

inline void check_streaming_fp_memory_classes() {
  const auto host = sme_host(64);
  const uml::cpu::HostCapabilitiesScope scope{host};
  std::size_t accepted = 0;
  std::size_t rejected = 0;
  std::uint64_t state = 0x9e37'79b9'7f4a'7c15ULL;
  for (const auto &row : arm64::detail::fp_simd_streaming_classes) {
    const auto word = row.value | (~row.mask & 0x0400U);
    if (row.advsimd || !streaming_fp(word) ||
        (word & 0x0e00'0000U) != 0x0c00'0000U)
      continue;
    const bool decodes = arm64::jit::decode_streaming_fp_memory(word).has_value();
    accepted += decodes;
    rejected += !decodes;
    check_streaming_memory_operands(row, word, decodes, state);
  }
  std::fprintf(stderr, "streaming FP memory classes: %zu accepted, %zu rejected\n",
               accepted, rejected);
  require(accepted == 89U && rejected == 128U,
          "streaming FP memory class inventory changed");
}

inline void check_sm0_spill_builder_metadata() {
  const auto spills = sm0_vector_length::spills();
  require(!spills.empty());
  for (const bool sme2 : {false, true}) {
    for (const unsigned svl : {16U, 64U, 256U}) {
      const auto host = sme_host(svl, sme2);
      const uml::cpu::HostCapabilitiesScope scope{host};
      for (const auto &spill : spills) {
        const std::array guest{spill.word(), system_call};
        for (const auto mode : {std::uint8_t{0}, arm64::svcr_za}) {
          require(v2::unit_length(guest, false, mode) == guest.size());
          v2::UnitBuilder unit{0x4f58'8000U, guest.size()};
          v2::lower_unit(unit, guest, mode);
          require(unit.ok() && !v2_exit_test::exits_illegal(unit));
          require(unit.uses_vectors() == !spill.predicate,
                  "SM=0 spill advertised the wrong vector state");
          require(unit.store_mask() == static_cast<unsigned>(spill.store),
                  "SM=0 spill advertised the wrong write mask");
        }
      }
    }
  }
}

struct SmeControlForm final {
  std::uint32_t word;
  bool needs_za;
  bool needs_sme2;
};
inline constexpr std::array sme_control_forms{
    SmeControlForm{0x04bf'5823U, false, false}, // rdsvl x3, #1
    SmeControlForm{0x0424'5fe3U, false, false}, // addsvl x3, x4, #-1
    SmeControlForm{0x047f'585fU, false, false}, // addspl sp, sp, #2
    SmeControlForm{0xd503'477fU, false, false}, // smstart
    SmeControlForm{0xd503'467fU, false, false}, // smstop
    SmeControlForm{0xd503'437fU, false, false}, // smstart sm
    SmeControlForm{0xd503'447fU, false, false}, // smstop za
    SmeControlForm{0xd51b'4240U, false, false}, // msr svcr, x0
    SmeControlForm{0xd53b'4240U, false, false}, // mrs x0, svcr
    SmeControlForm{0xd53b'd0a1U, false, false}, // mrs x1, tpidr2_el0
    SmeControlForm{0xd51b'd0a1U, false, false}, // msr tpidr2_el0, x1
    SmeControlForm{0xe100'2043U, true, false},  // ldr za[w13, 3], [x2, #3, mul vl]
    SmeControlForm{0xe120'03e0U, true, false},  // str za[w12, 0], [sp]
    SmeControlForm{0xc008'00ffU, true, false},  // zero {za}
    SmeControlForm{0xe11f'80a0U, true, true},   // ldr zt0, [x5]
    SmeControlForm{0xe13f'83e0U, true, true},   // str zt0, [sp]
    SmeControlForm{0xc048'0001U, true, true},   // zero {zt0}
};

inline void check_sme_control_profiles(const auto &is_illegal) {
  for (const bool sme2 : {true, false}) {
    const auto host = sme_host(64, sme2);
    const uml::cpu::HostCapabilitiesScope scope{host};
    for (const auto &form : sme_control_forms)
      for (std::uint8_t mode = 0; mode <= arm64::svcr_mask; ++mode) {
        const bool expected = (form.needs_sme2 && !sme2) ||
                              (form.needs_za && (mode & arm64::svcr_za) == 0U);
        if (is_illegal(form.word, mode) != expected) {
          std::fprintf(stderr, "%08x mode %u sme2 %d: expected %s\n",
                       form.word, mode, sme2, expected ? "illegal" : "legal");
          require(false, "wrong SME control-form disposition");
        }
      }
    /* MSR SVCR immediates outside SM, ZA and SMZA stay unallocated. */
    for (const std::uint32_t unallocated :
         {0xd503'407fU, 0xd503'417fU, 0xd503'487fU, 0xd503'4f7fU})
      require(is_illegal(unallocated, 0));
  }
}

inline void check_v2_sme_control_forms() {
  const auto is_illegal = [](std::uint32_t word, std::uint8_t mode) {
    const std::array guest{word};
    v2::UnitBuilder unit{0x4f30'0000U, guest.size()};
    v2::lower_unit(unit, guest, mode);
    require(unit.ok(), "SME control-form translation could not be built");
    return v2_exit_test::exits_illegal(unit);
  };
  check_sme_control_profiles(is_illegal);
  const auto bare = sme_host(0);
  const uml::cpu::HostCapabilitiesScope scope{bare};
  for (const auto &form : sme_control_forms)
    require(is_illegal(form.word, 0), "SME control form was legal without SME");
}

[[nodiscard]] inline bool fp_capture_expected(const std::string &name) {
  const auto starts = [&name](const char *prefix) {
    return name.rfind(prefix, 0) == 0;
  };
  return (starts("F") || starts("BF") || starts("SCVTF") ||
          starts("UCVTF")) &&
         name != "FABS" && name != "FNEG" && name != "FCPY" &&
         name != "FDUP" && !starts("FMOV") && !starts("FIRSTP");
}

inline void check_v2_streaming_fp_capture(const std::filesystem::path &bindings) {
  const auto host = sme_host(64);
  const uml::cpu::HostCapabilitiesScope scope{host};
  const auto features = arm64::implemented_sme_features(host);
  std::size_t raising = 0;
  std::size_t nonraising = 0;
  for (const auto &witness : witnesses(bindings)) {
    if (witness.section != "SVE")
      continue;
    const auto *row =
        arm64::detail::decode_sme(witness.word, features, host.sme_svl_bytes);
    if (row == nullptr || !arm64::jit::implements_sme_row(*row) ||
        arm64::jit::implements_sme_form(row->form))
      continue;
    const bool expected = fp_capture_expected(witness.form);
    for (const auto mode : {arm64::svcr_sm, arm64::svcr_mask}) {
      const std::array guest{witness.word};
      v2::UnitBuilder unit{0x4f58'8000U, guest.size()};
      v2::lower_unit(unit, guest, mode);
      require(unit.ok() && !v2_exit_test::exits_illegal(unit));
      constexpr auto capture_fpsr = 0xd53b'4420U | v2::scratch1;
      const auto captures = std::ranges::count(unit.words(), capture_fpsr);
      if (captures != static_cast<int>(expected)) {
        std::fprintf(stderr, "%s %s %08x mode %u: %td FPSR reads, expected %u\n",
                     witness.id.c_str(), witness.form.c_str(), witness.word,
                     mode, captures, static_cast<unsigned>(expected));
        require(false, "streaming FP capture did not match the instruction form");
      }
    }
    raising += expected;
    nonraising += !expected;
  }
  require(raising > 60U && nonraising != 0U);
}

} // namespace uml::emulator::tests::sme_translation_test
