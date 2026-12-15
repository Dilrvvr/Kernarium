// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "cpu/arm64/jit/v2/v2_unit.hpp"

namespace uml::emulator::tests::v2_exit_test {

namespace v2 = uml::cpu::arm64::jit::v2;

[[nodiscard]] inline bool exits_illegal(v2::UnitBuilder &unit) {
  for (const auto &fixup : unit.fixups().fixups())
    if (fixup.external && fixup.kind == v2::FixupKind::branch26 &&
        fixup.target == v2::thunk_exit_offset(v2::Event::illegal_instruction))
      return true;
  return false;
}


} // namespace uml::emulator::tests::v2_exit_test
