// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "jit_runtime_contract.hpp"

#include <cstddef>
#include <cstdint>
#include <span>

/* The shared frame of the AArch32 translations (jit_a32_frame.S). A
 * translation's first words jump to an enter routine with x0-x2 as the
 * executor passed them and x3 the address of the body; its exits jump to the
 * leave routine. The routines are assembly, so what they hard-code is
 * checked here. */
extern "C" void uml_arm64_jit_a32_enter() noexcept;
extern "C" void uml_arm64_jit_a32_enter_kept() noexcept;
extern "C" void uml_arm64_jit_a32_leave() noexcept;
/* The cold paths of a translation with kept registers, a template
 * (jit_a32_cold.S), and its size and literal offset in bytes. */
extern "C" const std::uint32_t uml_arm64_jit_a32_cold[];
extern "C" const std::uint32_t uml_arm64_jit_a32_cold_layout[];

namespace uml::cpu::arm64::jit {

static_assert(maximum_chain_instructions == 4096);
static_assert(offsetof(JitChainState, remaining_instructions) == 0);
static_assert(offsetof(JitChainState, link_selector) == 24);
static_assert(offsetof(JitChainState, indirect_miss) == 16);
static_assert(offsetof(JitChainState, indirect_source_pc) == 32);
static_assert(pack_jit_result(Event::continued, 0) == 0);

/* The template with its literals filled: what an arena copies into each slab
 * for the translations' BLs to reach (JitRelocationKind::cold_routine). */
[[nodiscard]] std::span<const std::uint32_t> a32_cold_routine() noexcept;

} // namespace uml::cpu::arm64::jit
