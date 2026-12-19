#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The suites of the AArch32 instruction corpus whose golden is a Cortex-A72
measurement that the profile follows.

- conditional: a word the profile leaves undefined, with a condition that fails
  and one that passes: an A32 word whose condition field is EQ, and a Thumb
  word as the one slot of an IT EQ block. The Cortex-A72 raises the
  undefined-instruction exception (SIGILL) at the word whatever the condition,
  for a coprocessor access the profile refuses or an instruction it leaves out
  (profile), an encoding nothing allocates (unallocated) and UDF in an IT
  block; the engines raise the event likewise. The words are asked of the
  oracle, which decides; an extension the profile may have is not among them,
  since an oracle without it records the word as undefined and a host with it
  does not.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

from a32_corpus_plan import (  # noqa: E402
    FEATURES,
    ISA_LETTER,
    Case,
    Context,
    word_of,
)

NOP_A = 0xE320F000
NOP_T = 0xBF00
IT_EQ = 0xBF08  # IT EQ, one slot
Z_CLEAR, Z_SET = 0x00000000, 0x40000000  # the flags a failing and a passing EQ start in

# The words, by decode result: A32 words carry the condition EQ, T16 words are
# the halfword in the high half, T32 words their halfwords high first. The
# tables are what the oracle was asked, chosen from the decoder's samples of
# each reason.
WORDS = {
    "a32 profile": [
        0x01000070,
        0x0100B200,
        0x0120F205,
        0x01400070,
        0x014F0000,
        0x01600066,
        0x01600070,
        0x036FFFFF,
        0x08538000,
        0x08D08000,
        0x08F08000,
        0x0C295E00,
        0x0C325E00,
        0x0C41EE00,
        0x0C5C6E00,
        0x0C825E00,
        0x0C925E00,
        0x0C9F5E05,
        0x0D0C5E00,
        0x0D185E00,
        0x0D225E00,
        0x0D345E00,
        0x0E003E10,
        0x0E100F10,
        0x0E10CE10,
        0x0EE00A10,
        0x0EE0CA10,
        0x0EF01A10,
    ],
    "a32 unallocated": [
        0x0601A6D3,
        0x0601EC37,
        0x06023018,
        0x06024E74,
        0x06026258,
        0x0602DD10,
        0x0602E9B6,
        0x0602F278,
        0x0602F430,
        0x0602F8FA,
        0x07F000F0,
        0x0C0001FD,
        0x0C0009DA,
        0x0C001B94,
        0x0C002908,
        0x0C002AF8,
        0x0C006B9E,
        0x0C008A1B,
        0x0C00DB79,
        0x0C00E92D,
        0x0C01396A,
        0x0E0182E3,
        0x0E01DC6E,
        0x0E0275AE,
        0x0E02AC61,
        0x0E02ADEA,
        0x0E02D597,
        0x0E02FE40,
        0x0E03A130,
        0x0E04E88D,
        0x0E050038,
        0x0E100710,
    ],
    "t32 profile": [
        0xE80DC000,
        0xE810C000,
        0xE98DC000,
        0xE99CC000,
        0xEC205E00,
        0xEC345E00,
        0xEC4BCE00,
        0xEC5E1E00,
        0xEC8E5E00,
        0xEC975E00,
        0xED045E00,
        0xED1E5E00,
        0xED1F5ECF,
        0xED215E00,
        0xED355E00,
        0xEE008E10,
        0xEE100F10,
        0xEE101E10,
        0xEEE00A10,
        0xEEE01A10,
        0xEEF07A10,
        0xF3888020,
        0xF3DE8F00,
        0xF3E08620,
        0xF3FF8000,
        0xF3FF8600,
        0xF78F8001,
        0xF78F8002,
        0xF78F8003,
        0xF7E08000,
        0xF7F08000,
    ],
    "t32 unallocated": [
        0xE8D026B5,
        0xEAB27B64,
        0xEB983992,
        0xEC42F160,
        0xED255432,
        0xEDBD6305,
        0xEE7F1EE8,
        0xEF2B307C,
        0xEFB39414,
        0xF0AC44FB,
        0xF12FEEDF,
        0xF218397B,
        0xF2FD0937,
        0xF3D317E9,
        0xF438EBA1,
        0xF53C4C3A,
        0xF59A78EE,
        0xF6EC7B7D,
        0xF77C1DD2,
        0xF8288235,
        0xF8F6E4DC,
        0xF984CDD1,
        0xFA4CF826,
        0xFB45B2FA,
        0xFB8E468D,
        0xFCBB8474,
        0xFD36D343,
        0xFE2C05C1,
        0xFED283BA,
        0xFF8F0BC4,
    ],
    "t16 profile": [
        0xB61C0000,
        0xB64B0000,
        0xBA930000,
        0xBAA30000,
    ],
    "t16 unallocated": [
        0xB6EA0000,
        0xB6FA0000,
        0xB76F0000,
        0xB7EB0000,
        0xB83A0000,
        0xB8D60000,
    ],
}

# UDF is accepted by the decoder and raises the event as an instruction does.
PERMANENT = {"UDF_T1": ("T16", 0xDE000000), "UDF_T2": ("T32", 0xF7F1A001)}


def conditional_case(
    context: Context, name: str, form: str, isa: str, word: int, it: int, index: int, flags: int
) -> Case:
    lead = index % 3
    letter = ISA_LETTER[isa]
    program = [NOP_A if isa == "A32" else NOP_T] * lead
    if it:
        program.append(0xBF00 | it)
    program += word_of(isa, word)
    return Case(
        "conditional",
        name,
        form,
        letter,
        tuple(program),
        lead + (1 if it else 0),
        f"pattern-{letter.lower()}",
        {"apsr": flags},
    )


def suite_conditional(context: Context) -> list[Case]:
    cases = []
    index = 0
    for key, words in WORDS.items():
        isa, reason = key.split()
        isa = isa.upper()
        for word in words:
            it = 0 if isa == "A32" else IT_EQ & 0xFF
            got = context.reference.decode(isa, word, it, FEATURES)
            if (got.status, got.reason) != ("undefined", reason):
                raise SystemExit(
                    f"conditional: {isa} {word:08x} is {got.status} {got.reason} in the model, "
                    f"not undefined {reason}"
                )
            for suffix, flags in (("z0", Z_CLEAR), ("z1", Z_SET)):
                cases.append(
                    conditional_case(
                        context,
                        f"{got.form or 'Undefined'}/{reason}.{index}.{suffix}",
                        got.form or "Undefined",
                        isa,
                        word,
                        it,
                        index,
                        flags,
                    )
                )
            index += 1
    for form, (isa, word) in PERMANENT.items():
        got = context.reference.decode(isa, word, IT_EQ & 0xFF, FEATURES)
        if (got.form, got.status, got.cond) != (form, "ok", 14):
            raise SystemExit(
                f"conditional: {isa} {word:08x} is {got.form} {got.status} under condition "
                f"{got.cond} in the model, not {form} under 14 (always)"
            )
        for suffix, flags in (("z0", Z_CLEAR), ("z1", Z_SET)):
            cases.append(
                conditional_case(
                    context,
                    f"{form}/permanent.{index}.{suffix}",
                    form,
                    isa,
                    word,
                    IT_EQ & 0xFF,
                    index,
                    flags,
                )
            )
        index += 1
    return cases


SUITES = {"conditional": suite_conditional}
