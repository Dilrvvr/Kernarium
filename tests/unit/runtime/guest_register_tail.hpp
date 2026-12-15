// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "uml_darwin_abi.h"

#include <cstddef>

namespace uml::testing {

/* The native bridge's contiguous task image. PACGA finds the generic key
 * in the register prefix by looking back from the saved FP vectors. */
struct GuestRegisterImage final {
	darwin_uml_guest_registers registers{};
	darwin_uml_guest_fp_registers fp{};
	darwin_uml_guest_sme_registers sme{};
};

static_assert(offsetof(GuestRegisterImage, fp) ==
	      DARWIN_UML_ABI_GUEST_REGISTERS_SIZE);
static_assert(offsetof(GuestRegisterImage, fp) ==
	      offsetof(darwin_uml_guest_registers, pacga_key) +
		      sizeof(darwin_uml_guest_registers::pacga_key));
static_assert(offsetof(GuestRegisterImage, sme) -
		      offsetof(GuestRegisterImage, fp) ==
	      DARWIN_UML_ABI_GUEST_SME_REGISTERS_OFFSET);
static_assert(sizeof(GuestRegisterImage) - offsetof(GuestRegisterImage, fp) ==
	      DARWIN_UML_ABI_GUEST_ARM64_TAIL_SIZE);

/* FP/SME storage for tests of the tail alone. Use GuestRegisterImage at a
 * native entry that can execute PACGA. */
struct GuestFpTail final : darwin_uml_guest_fp_registers {
	darwin_uml_guest_sme_registers sme;
};

static_assert(sizeof(GuestFpTail) == DARWIN_UML_ABI_GUEST_ARM64_TAIL_SIZE);
static_assert(sizeof(darwin_uml_guest_fp_registers) ==
	      DARWIN_UML_ABI_GUEST_SME_REGISTERS_OFFSET);
static_assert(sizeof(darwin_uml_guest_fp_registers) +
		      sizeof(darwin_uml_guest_sme_registers) ==
	      DARWIN_UML_ABI_GUEST_ARM64_TAIL_SIZE);

} // namespace uml::testing
