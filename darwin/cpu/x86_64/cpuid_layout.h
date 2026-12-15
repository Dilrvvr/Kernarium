/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

/* Immutable table layout shared by the CPUID reader and the gadget. */
#define UML_X86_CPUID_LEAF_SIZE 24
#define UML_X86_CPUID_WORDS_OFFSET 8
#define UML_X86_CPUID_ANY_SUBLEAF 0xffffffff
#define UML_X86_CPUID_END 0xffffffff
