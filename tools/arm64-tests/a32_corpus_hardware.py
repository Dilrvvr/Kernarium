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
- measured: the encodings the XML calls UNPREDICTABLE that a Cortex-A72 runs and
  the profile therefore runs (a flagless MOV of a low register to itself or
  another in an IT block, a conditional CSDB, SSBB and PSSBB in an IT block, and
  CPS with an empty mask), with the neighbours it faults on, from the first-slot
  state of an IT block and from outside one, over the flags that do and do not
  pass the condition.
- executes: the words the XML leaves undefined or UNPREDICTABLE that a Cortex-A72
  runs and the profile therefore runs: LDM and STM of the user registers with
  the write-back bit clear or set (the core writes nothing back) and with an
  empty list (a NOP), an A32 LDRD or STRD whose P bit is clear and W bit set,
  a T32 STRD with the PC as its base, SETEND LE, MSR with the x field and bit 9
  clear (bit 9 of a register's value, or of an immediate), and the reads of
  PMUSERENR, TPIDRURO, TPIDRURW, CNTFRQ and JIDR, which leave the flags when
  the register is the PC (JIDR clears them). Some rows are neighbours the
  core faults on: a load of user registers with the PC in the list, MSR of
  the SPSR, and the reads and writes of a register nothing names. The store
  with the PC as its base is placed so that it stores beyond the program and
  is read back, or faults at the address it computes, since a store onto the
  program is not defined for an instruction cache. SETEND BE is not a row:
  the core enters the big-endian mode, which the profile refuses and the
  decoder tests pin.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

from a32_corpus_plan import (  # noqa: E402
    FEATURES,
    ISA_LETTER,
    Case,
    Context,
    corpus,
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


# The measured words: the class, the form the decoder gives, the first halfword
# or the word, and whether the Cortex-A72 raises the event. T16 words are
# stored in the high half. The words in an IT block run as the first slot of
# ITE EQ and are followed by the second slot MOVNE r6, #1, which runs exactly
# when the first slot's condition failed, so an IT state that did not advance
# shows in r6.
MEASURED = (
    # U03: T16 MOV (register) T2, 0x0000..0x003f, in an IT block
    ("it", "MOV_r_T2", "T16", 0x00080000, False),
    ("it", "MOV_r_T2", "T16", 0x00000000, False),
    ("it", "MOV_r_T2", "T16", 0x00190000, False),
    ("it", "MOV_r_T2", "T16", 0x003F0000, False),
    # U04: CSDB with a condition, and CSDB.W in an IT block
    ("cond", "CSDB_A1", "A32", 0x0320F014, False),
    ("cond", "CSDB_A1", "A32", 0x1320F014, False),
    ("it", "CSDB_T1", "T32", 0xF3AF8014, False),
    # U05: SSBB and PSSBB in an IT block
    ("it", "SSBB_T1", "T32", 0xF3BF8F40, False),
    ("it", "PSSBB_T1", "T32", 0xF3BF8F44, False),
    # U06: CPS with an empty mask
    ("empty", "CPSIE_A1_AS", "A32", 0xF1080000, False),
    ("empty", "CPSIE_A1_ASM", "A32", 0xF10A0000, False),
    ("empty", "CPSID_A1_AS", "A32", 0xF10C0000, False),
    ("empty", "CPSID_A1_ASM", "A32", 0xF10E0000, False),
    ("empty", "CPSIE_T2_AS", "T32", 0xF3AF8400, False),
    ("empty", "CPSIE_T2_ASM", "T32", 0xF3AF8500, False),
    ("empty", "CPSID_T2_AS", "T32", 0xF3AF8600, False),
    ("empty", "CPSID_T2_ASM", "T32", 0xF3AF8700, False),
    ("empty", "CPSIE_T1_AS", "T16", 0xB6600000, True),
    ("empty", "CPSID_T1_AS", "T16", 0xB6700000, True),
    # CPS with a mask outside an IT block, which runs
    ("mask", "CPSIE_A1_AS", "A32", 0xF1080080, False),
    ("mask", "CPSIE_T2_AS", "T32", 0xF3AF8480, False),
    ("mask", "CPSIE_T1_AS", "T16", 0xB6620000, False),
)
# The flags a case starts in: two that fail EQ and two that pass it, each with
# the Q flag and the GE bits set differently.
FLAG_SETS = (0x080F0000, 0xB0050000, 0x480A0000, 0xF8000000)
# r0, r1, r3 and r7 for the register rows: zero, negative and positive values.
REGISTER_ROWS = (
    {"r0": 0, "r1": 0x80000001, "r3": 3, "r7": 0x7FFFFFF0},
    {"r0": 0x7FFFFFF0, "r1": 0, "r3": 0xFFFFFFF3, "r7": 0x80000010},
)
ITE_EQ = 0xBF0C
MOVNE_R6_T = 0x2601


def measured_case(
    context: Context, kind: str, form: str, isa: str, word: int, faults: bool, index: int
) -> list[Case]:
    in_block = kind == "it"
    state = ITE_EQ & 0xFF if in_block else 0
    got = context.reference.decode(isa, word, state, FEATURES)
    runs = got.status in ("ok", "nop") and got.reason == "none"
    if got.form != form or runs == faults or (faults and got.reason != "unpredictable"):
        raise SystemExit(
            f"measured: {isa} {word:08x} is {got.form} {got.status} {got.reason} in the model, "
            f"not {form} {'undefined' if faults else 'executing'}"
        )
    letter = ISA_LETTER[isa]
    lead = index % 3
    program = [NOP_A if isa == "A32" else NOP_T] * lead
    if in_block:
        program.append(ITE_EQ)
    program += word_of(isa, word)
    if in_block:
        program.append(MOVNE_R6_T)
    cases = []
    for number, flags in enumerate(FLAG_SETS):
        rows = REGISTER_ROWS if kind == "it" else REGISTER_ROWS[:1]
        for row, registers in enumerate(rows):
            cases.append(
                Case(
                    "measured",
                    f"{form}/{kind}.{word:08x}.{number}{row}",
                    form,
                    letter,
                    tuple(program),
                    lead + (1 if in_block else 0),
                    f"pattern-{letter.lower()}",
                    {**registers, "apsr": flags},
                )
            )
    return cases


def suite_measured(context: Context) -> list[Case]:
    cases = []
    for index, (kind, form, isa, word, faults) in enumerate(MEASURED):
        cases += measured_case(context, kind, form, isa, word, faults, index)
    return cases


# The words that run. A case is the word, what precedes and follows it, the
# state it starts in, and whether the model runs it: the neighbours the
# Cortex-A72 faults on and the model refuses are rows with the flag false.
EXECUTES_BASE = corpus.DATA_BASE + 0x1080
READ_BACK_ORIGIN = 0x400
CODE_END = corpus.CODE_SIZE
LDRD_R10_R9 = (0xE9D9, 0xAB00)  # LDRD r10, r11, [r9]
MRS_R4_A = 0xE10F4000  # MRS r4, APSR
MRS_R4_T = (0xF3EF, 0x8400)
LDR_R2_R0_A = 0xE5902000
LDR_R2_R0_T = 0x6802
SETEND_LE_A = 0xF1010000
SETEND_LE_T = 0xB650
USER_MODES = {"ia": (0, 1), "ib": (1, 1), "da": (0, 0), "db": (1, 0)}


def runs_as_modelled(context: Context, isa: str, word: int, it_state: int, runs: bool) -> str:
    """The form the model gives a word, after checking that it runs, or not."""
    got = context.reference.decode(isa, word, it_state, FEATURES)
    if (got.status in ("ok", "nop") and got.reason == "none") != runs:
        raise SystemExit(
            f"executes: {isa} {word:08x} is {got.status} {got.reason} in the model, "
            f"not {'executing' if runs else 'undefined'}"
        )
    return got.form or "Undefined"


def executes_case(
    context: Context,
    name: str,
    isa: str,
    word: int,
    runs: bool,
    initial: dict[str, int],
    before: tuple[int, ...] = (),
    after: tuple[int, ...] = (),
    it_state: int = 0,
    origin: int = 0,
) -> Case:
    form = runs_as_modelled(context, isa, word, it_state, runs)
    letter = ISA_LETTER[isa]
    return Case(
        "executes",
        f"{form}/{name}",
        form,
        letter,
        before + word_of(isa, word) + after,
        len(before),
        f"pattern-{letter.lower()}",
        initial,
        origin=origin,
    )


def user_block_cases(context: Context) -> list[Case]:
    """LDM and STM of the user registers: as the plain instruction with the
    same list, without a write-back whether the W bit is set or not; an
    exception return (the PC in a load) faults, as the W bit set does."""

    def word(cond: int, mode: str, load: int, regs: int, wback: int = 0, rn: int = 0) -> int:
        p, u = USER_MODES[mode]
        return (
            cond << 28
            | 0b100 << 25
            | p << 24
            | u << 23
            | 1 << 22
            | wback << 21
            | load << 20
            | rn << 16
            | regs
        )

    cases = []
    for mode in USER_MODES:
        for load in (1, 0):
            for regs in (0x0006, 0x001E, 0x0003, 0x0072):
                cases.append(
                    executes_case(
                        context,
                        f"w-{mode}-{'ld' if load else 'st'}.{regs:04x}",
                        "A32",
                        word(14, mode, load, regs, 1),
                        True,
                        {"r0": EXECUTES_BASE},
                    )
                )
    for rn, regs in ((3, 0x0178), (12, 0x0006), (14, 0x00FF), (13, 0x0006)):
        for load in (1, 0):
            cases.append(
                executes_case(
                    context,
                    f"w-base{rn}-{'ld' if load else 'st'}.{regs:04x}",
                    "A32",
                    word(14, "ia", load, regs, 1, rn),
                    True,
                    {f"r{rn}": EXECUTES_BASE},
                )
            )
    for mode in ("ia", "db"):
        for regs in (0x8000, 0x8002, 0xC000):
            cases.append(
                executes_case(
                    context,
                    f"w-{mode}-st.{regs:04x}",
                    "A32",
                    word(14, mode, 0, regs, 1),
                    True,
                    {"r0": EXECUTES_BASE},
                )
            )
    for load in (1, 0):
        cases.append(
            executes_case(
                context,
                f"w-unaligned-{'ld' if load else 'st'}",
                "A32",
                word(14, "ia", load, 0x0006, 1),
                True,
                {"r0": EXECUTES_BASE + 2},
            )
        )
    # The list is empty: the core does nothing, whatever the base, even where
    # a transfer would fault (a base nothing maps, the PC) or write back.
    for mode in USER_MODES:
        for load in (1, 0):
            for wback in (0, 1):
                cases.append(
                    executes_case(
                        context,
                        f"empty-{mode}-{'ld' if load else 'st'}{wback}",
                        "A32",
                        word(14, mode, load, 0, wback),
                        True,
                        {"r0": EXECUTES_BASE},
                    )
                )
    for rn, base in ((0, 0x10), (0, EXECUTES_BASE + 2), (13, EXECUTES_BASE), (14, 0), (15, 0)):
        for load in (1, 0):
            for wback in (0, 1):
                cases.append(
                    executes_case(
                        context,
                        f"empty-base{rn}.{base & 0xFFFF:x}-{'ld' if load else 'st'}{wback}",
                        "A32",
                        word(14, "ia", load, 0, wback, rn),
                        True,
                        {f"r{rn}": base} if rn != 15 else {},
                    )
                )
    for suffix, flags in (("z0", Z_CLEAR), ("z1", Z_SET)):
        for load in (1, 0):
            cases.append(
                executes_case(
                    context,
                    f"empty-eq-{'ld' if load else 'st'}.{suffix}",
                    "A32",
                    word(0, "ia", load, 0, 1),
                    True,
                    {"r0": EXECUTES_BASE, "apsr": flags},
                )
            )
    for mode in USER_MODES:
        for load in (1, 0):
            for regs in (0x0006, 0x001E, 0x0003, 0x0072):
                cases.append(
                    executes_case(
                        context,
                        f"{mode}-{'ld' if load else 'st'}.{regs:04x}",
                        "A32",
                        word(14, mode, load, regs),
                        True,
                        {"r0": EXECUTES_BASE},
                    )
                )
    for mode in ("ia", "db"):
        for regs in (0x8000, 0x8002, 0xC000):
            cases.append(
                executes_case(
                    context,
                    f"{mode}-st.{regs:04x}",
                    "A32",
                    word(14, mode, 0, regs),
                    True,
                    {"r0": EXECUTES_BASE},
                )
            )
    for suffix, flags in (("z0", Z_CLEAR), ("z1", Z_SET)):
        for load in (1, 0):
            cases.append(
                executes_case(
                    context,
                    f"eq-{'ld' if load else 'st'}.{suffix}",
                    "A32",
                    word(0, "ia", load, 0x0006),
                    True,
                    {"r0": EXECUTES_BASE, "apsr": flags},
                )
            )
            cases.append(
                executes_case(
                    context,
                    f"w-eq-{'ld' if load else 'st'}.{suffix}",
                    "A32",
                    word(0, "ia", load, 0x0006, 1),
                    True,
                    {"r0": EXECUTES_BASE, "apsr": flags},
                )
            )
        for cond in (14, 0):
            for wback in (0, 1):
                cases.append(
                    executes_case(
                        context,
                        f"return{'-w' if wback else ''}-{cond:x}.{suffix}",
                        "A32",
                        word(cond, "ia", 1, 0x8002, wback),
                        False,
                        {"r0": EXECUTES_BASE, "apsr": flags},
                    )
                )
    cases.append(
        executes_case(
            context,
            "unaligned-ld",
            "A32",
            word(14, "ia", 1, 0x0006),
            True,
            {"r0": EXECUTES_BASE + 2},
        )
    )
    cases.append(
        executes_case(
            context,
            "unaligned-st",
            "A32",
            word(14, "ia", 0, 0x0006),
            True,
            {"r0": EXECUTES_BASE + 2},
        )
    )
    return cases


def pair_cases(context: Context) -> list[Case]:
    """An A32 LDRD or STRD whose P bit is clear and W bit set: the
    post-indexed instruction, which the XML leaves to the implementation."""

    def word(cond: int, load: int, immediate: int, up: int, rt: int, offset: int) -> int:
        low = (offset & 0xF) if immediate else offset
        high = (offset >> 4) << 8 if immediate else 0
        return (
            cond << 28
            | up << 23
            | immediate << 22
            | 1 << 21
            | rt << 12
            | high
            | (0xD if load else 0xF) << 4
            | low
        )

    cases = []
    for load in (1, 0):
        for immediate in (1, 0):
            for up in (1, 0):
                for offset in (8, 0x24) if immediate else (4, 5):
                    cases.append(
                        executes_case(
                            context,
                            f"{'ld' if load else 'st'}-{'i' if immediate else 'r'}"
                            f"{'u' if up else 'd'}.{offset:02x}",
                            "A32",
                            word(14, load, immediate, up, 2, offset),
                            True,
                            {"r0": EXECUTES_BASE, "r4": 0x10, "r5": 0xFFFFFFF0},
                        )
                    )
    for step in (2, 4):
        for load in (1, 0):
            cases.append(
                executes_case(
                    context,
                    f"unaligned-{'ld' if load else 'st'}.{step}",
                    "A32",
                    word(14, load, 1, 1, 2, 8),
                    True,
                    {"r0": EXECUTES_BASE + step},
                )
            )
    for suffix, flags in (("z0", Z_CLEAR), ("z1", Z_SET)):
        for load in (1, 0):
            cases.append(
                executes_case(
                    context,
                    f"eq-{'ld' if load else 'st'}.{suffix}",
                    "A32",
                    word(0, load, 1, 1, 4, 8),
                    True,
                    {"r0": EXECUTES_BASE, "apsr": flags},
                )
            )
    return cases


def pc_store_cases(context: Context) -> list[Case]:
    """A T32 STRD (immediate) whose base is the PC, which is the PC with the low
    two bits clear: the store lands past the program and is read back, or
    falls off the region and faults at the address computed. The write-back
    the encoding names is dropped."""

    def word(p: int, u: int, w: int, rt: int, rt2: int, imm8: int) -> int:
        return 0xE84F0000 | p << 24 | u << 23 | w << 21 | rt << 12 | rt2 << 8 | imm8

    def target(address: int, p: int, u: int, imm8: int) -> int:
        base = (address + 4) & ~3
        return base + (imm8 * 4 if u else -imm8 * 4) if p else base

    cases = []
    nop = (0xBF00,)
    for lead in (0, 1):
        for u, w, rt, rt2 in (
            (1, 0, 2, 3),
            (1, 1, 2, 3),
            (0, 0, 2, 3),
            (0, 1, 2, 3),
            (1, 1, 0, 1),
            (0, 0, 4, 5),
        ):
            address = corpus.CODE_BASE + READ_BACK_ORIGIN + 2 * lead
            aimed = target(address, 1, u, 0x10)
            cases.append(
                executes_case(
                    context,
                    f"read-back.{lead}{u}{w}.{rt}",
                    "T32",
                    word(1, u, w, rt, rt2, 0x10),
                    True,
                    {"r9": aimed},
                    nop * lead,
                    LDRD_R10_R9,
                    origin=READ_BACK_ORIGIN,
                )
            )
    for suffix, flags in (("z0", Z_CLEAR), ("z1", Z_SET)):
        address = corpus.CODE_BASE + READ_BACK_ORIGIN + 2
        cases.append(
            executes_case(
                context,
                f"read-back-eq.{suffix}",
                "T32",
                word(1, 1, 1, 2, 3, 0x10),
                True,
                {"r9": target(address, 1, 1, 0x10), "apsr": flags},
                (0xBF08,),
                LDRD_R10_R9,
                it_state=0x08,
                origin=READ_BACK_ORIGIN,
            )
        )
    # At the end of the code region the store runs off it; at the start the
    # store falls below it.
    for origin, p, u, w, imm8 in (
        (CODE_END - 4, 0, 0, 1, 0),
        (CODE_END - 4, 0, 0, 1, 3),
        (CODE_END - 4, 0, 1, 1, 2),
        (CODE_END - 4, 1, 1, 0, 0),
        (CODE_END - 4, 1, 1, 0, 4),
        (CODE_END - 4, 1, 1, 1, 1),
        (CODE_END - 10, 1, 1, 0, 2),
        (CODE_END - 10, 1, 1, 1, 3),
        (0, 1, 0, 0, 4),
        (0, 1, 0, 1, 9),
        (2, 1, 0, 0, 4),
        (2, 1, 0, 1, 9),
    ):
        cases.append(
            executes_case(
                context,
                f"fault-{origin:04x}.{p}{u}{w}.{imm8:x}",
                "T32",
                word(p, u, w, 2, 3, imm8),
                True,
                {},
                origin=origin,
            )
        )
    return cases


def endian_cases(context: Context) -> list[Case]:
    """SETEND LE changes nothing: the load after it reads in the byte order of
    the data and the APSR it reads has the E bit clear. SETEND BE, which
    the profile refuses, turns the byte order the Cortex-A72 reads in."""
    cases = []
    for lead in range(3):
        cases.append(
            executes_case(
                context,
                f"a32.{lead}",
                "A32",
                SETEND_LE_A,
                True,
                {"r0": EXECUTES_BASE},
                (NOP_A,) * lead,
                (LDR_R2_R0_A, MRS_R4_A),
            )
        )
        cases.append(
            executes_case(
                context,
                f"t16.{lead}",
                "T16",
                SETEND_LE_T << 16,
                True,
                {"r0": EXECUTES_BASE},
                (NOP_T,) * lead,
                (LDR_R2_R0_T, *MRS_R4_T),
            )
        )
    # In an IT block it is a NOP that takes the slot: the one after it runs
    # under the block's condition, or the opposite.
    add_r1 = 0x3101  # ADD r1, #1
    for block, name in ((0xBF04, "itt"), (0xBF0C, "ite")):
        for suffix, flags in (("z0", Z_CLEAR), ("z1", Z_SET)):
            cases.append(
                executes_case(
                    context,
                    f"t16-{name}.{suffix}",
                    "T16",
                    SETEND_LE_T << 16,
                    True,
                    {"r0": EXECUTES_BASE, "apsr": flags},
                    (block,),
                    (add_r1, LDR_R2_R0_T, *MRS_R4_T),
                    it_state=block & 0xFF,
                )
            )
    return cases


MSR_R1_A = 0xE120F001  # MSR CPSR_<fields>, r1: the fields in bits 19:16
MSR_R1_T = (0xF380 | 1, 0x8000)  # the fields in bits 11:8 of the second halfword


def status_register_cases(context: Context) -> list[Case]:
    """MSR (register) with the x field and bit 9 of the register clear: it
    changes nothing but what the f and s fields it also names write, the
    other bits of the field being ignored. With bit 9 set it turns the byte
    order the Cortex-A72 reads in, which the profile leaves to the engines,
    and that only a failing condition lets a program survive."""
    values = (0x9F0F00FF, 0xF80FFDFF, 0x0000FDFF, 0x60050000 | 0xFC00)
    cases = []
    for mask in (0x2, 0x3, 0x6, 0x7, 0xA, 0xB, 0xE, 0xF):
        for index, value in enumerate(values):
            for flags in (0x00000000, 0x90050000):
                cases.append(
                    executes_case(
                        context,
                        f"a-m{mask:x}.{index}.{flags >> 28:x}",
                        "A32",
                        MSR_R1_A | mask << 16,
                        True,
                        {"r1": value, "apsr": flags},
                        (),
                        (MRS_R4_A,),
                    )
                )
    for mask in (0x2, 0x3, 0xA, 0xF):
        for index in (0, 3):
            for flags in (0x00000000, 0x90050000):
                cases.append(
                    executes_case(
                        context,
                        f"t-m{mask:x}.{index}.{flags >> 28:x}",
                        "T32",
                        MSR_R1_T[0] << 16 | MSR_R1_T[1] | mask << 8,
                        True,
                        {"r1": values[index], "apsr": flags},
                        (),
                        MRS_R4_T,
                    )
                )
    for suffix, flags in (("z0", Z_CLEAR), ("z1", Z_SET)):
        for mask in (0x2, 0xA):
            cases.append(
                executes_case(
                    context,
                    f"a-eq-m{mask:x}.{suffix}",
                    "A32",
                    MSR_R1_A & 0x0FFFFFFF | mask << 16,
                    True,
                    {"r1": 0xF8050000, "apsr": flags | 0x10000000},
                    (),
                    (MRS_R4_A,),
                )
            )
            cases.append(
                executes_case(
                    context,
                    f"t-it-m{mask:x}.{suffix}",
                    "T32",
                    MSR_R1_T[0] << 16 | MSR_R1_T[1] | mask << 8,
                    True,
                    {"r1": 0xF8050000, "apsr": flags | 0x10000000},
                    (IT_EQ,),
                    MRS_R4_T,
                    it_state=0x08,
                )
            )
    # Bit 9 set under a condition that fails: the instruction is skipped.
    for mask in (0x2, 0xA):
        cases.append(
            executes_case(
                context,
                f"a-eq-b9-m{mask:x}.z0",
                "A32",
                MSR_R1_A & 0x0FFFFFFF | mask << 16,
                True,
                {"r1": 0xF8050200, "apsr": Z_CLEAR | 0x10000000},
                (),
                (MRS_R4_A,),
            )
        )
        cases.append(
            executes_case(
                context,
                f"t-it-b9-m{mask:x}.z0",
                "T32",
                MSR_R1_T[0] << 16 | MSR_R1_T[1] | mask << 8,
                True,
                {"r1": 0xF8050200, "apsr": Z_CLEAR | 0x10000000},
                (IT_EQ,),
                MRS_R4_T,
                it_state=0x08,
            )
        )
    # The neighbours: the SPSR is not accessible from the user mode.
    cases.append(executes_case(context, "a-spsr", "A32", MSR_R1_A | 1 << 22 | 0x2 << 16, False, {}))
    cases.append(
        executes_case(
            context, "t-spsr", "T32", (MSR_R1_T[0] | 0x10) << 16 | MSR_R1_T[1] | 0x2 << 8, False, {}
        )
    )
    return cases


def status_cases(context: Context) -> list[Case]:
    """MSR (immediate) with the x field and bit 9 of the value clear: the
    bits a program can write are those of the f and s fields it also names,
    and the APSR read back says which. With bit 9 set it turns the byte
    order the Cortex-A72 reads in, which the profile refuses."""
    cases = []
    for mask in (0x2, 0x3, 0xA, 0x6, 0xE):
        for immediate in (0x4FF, 0xCFD, 0xC1C, 0xC01, 0x80F):
            for flags in (0x00000000, 0x90050000):
                cases.append(
                    executes_case(
                        context,
                        f"m{mask:x}.{immediate:03x}.{flags >> 28:x}",
                        "A32",
                        0xE320F000 | mask << 16 | immediate,
                        True,
                        {"apsr": flags},
                        (),
                        (MRS_R4_A,),
                    )
                )
    for suffix, flags in (("z0", Z_CLEAR), ("z1", Z_SET)):
        cases.append(
            executes_case(
                context,
                f"eq.{suffix}",
                "A32",
                0x032AF4FF,
                True,
                {"apsr": flags | 0x10000000},
                (),
                (MRS_R4_A,),
            )
        )
    return cases


READS = (("tpidruro", 0xEE1D0F70), ("tpidrurw", 0xEE1D0F50), ("cntfrq", 0xEE1E0F10))
STR_R1_A = 0x05801000  # STREQ r1, [r0]
STR_R2_A = 0x15802004  # STRNE r2, [r0, #4]
STR_R1_T = 0x6001  # STR r1, [r0]
STR_R2_T = 0x6042  # STR r2, [r0, #4]
ITT_EQ = 0xBF04


def read_into_pc_cases(context: Context) -> list[Case]:
    """MRC of TPIDRURO, TPIDRURW and CNTFRQ into the PC leaves the flags, as
    the read of PMUSERENR does and the read of JIDR does not (it clears them):
    the architecture sets the flags from the value. A read under EQ is
    followed by a store with the same condition and one with the opposite,
    which say whether the flags changed (a store is behind a skip that a run
    of instructions with one condition shares)."""
    cases = []
    for name, base in READS:
        for isa, letter in (("A32", "a"), ("T32", "t")):
            for flags in (0xF0000000, 0x50000000, 0x00000000):
                cases.append(
                    executes_case(
                        context,
                        f"{name}.{letter}15.{flags >> 28:x}",
                        isa,
                        base | 15 << 12,
                        True,
                        {"apsr": flags},
                    )
                )
    for name, base in READS + (("pmuserenr", 0xEE190F1E), ("jidr", 0xEEF00E10)):
        for suffix, flags in (("z0", Z_CLEAR), ("z1", Z_SET)):
            initial = {"apsr": flags | 0x10000000, "r0": EXECUTES_BASE, "r1": 5, "r2": 9}
            cases.append(
                executes_case(
                    context,
                    f"{name}.eq15.{suffix}",
                    "A32",
                    base & 0x0FFFFFFF | 15 << 12,
                    True,
                    initial,
                    (),
                    (STR_R1_A, STR_R2_A),
                )
            )
            cases.append(
                executes_case(
                    context,
                    f"{name}.ite15.{suffix}",
                    "T32",
                    base | 15 << 12,
                    True,
                    initial,
                    (ITE_EQ,),
                    (STR_R2_T,),
                    it_state=ITE_EQ & 0xFF,
                )
            )
            cases.append(
                executes_case(
                    context,
                    f"{name}.itt15.{suffix}",
                    "T32",
                    base | 15 << 12,
                    True,
                    initial,
                    (ITT_EQ,),
                    (STR_R1_T,),
                    it_state=ITT_EQ & 0xFF,
                )
            )
    return cases


def zero_read_cases(context: Context) -> list[Case]:
    """MRC of PMUSERENR and of JIDR reads zero, into the PC as well: that leaves
    the flags for PMUSERENR and clears them for JIDR. A neighbour is undefined."""
    cases = []
    for name, base in (("pmuserenr", 0xEE190F1E), ("jidr", 0xEEF00E10)):
        for rt in (0, 3, 12, 14, 15):
            word = base | rt << 12
            for isa, letter in (("A32", "a"), ("T32", "t")):
                for flags in (0xF0000000, 0x50000000) if rt == 15 else (0xF0000000,):
                    cases.append(
                        executes_case(
                            context,
                            f"{name}.{letter}{rt}.{flags >> 28:x}",
                            isa,
                            word,
                            True,
                            {"apsr": flags},
                        )
                    )
        for suffix, flags in (("z0", Z_CLEAR), ("z1", Z_SET)):
            cases.append(
                executes_case(
                    context,
                    f"{name}.eq.{suffix}",
                    "A32",
                    base & 0x0FFFFFFF | 3 << 12,
                    True,
                    {"apsr": flags},
                )
            )
            cases.append(
                executes_case(
                    context,
                    f"{name}.it.{suffix}",
                    "T32",
                    base | 3 << 12,
                    True,
                    {"apsr": flags},
                    (0xBF08,),
                    (),
                    it_state=0x08,
                )
            )
    for name, word in (
        ("other-opc2", 0xEE191F3E),
        ("other-opc1", 0xEE391F1E),
        ("other-crm", 0xEE191F1D),
        ("jidr-opc1", 0xEED01E10),
        ("jidr-crm", 0xEEF01E11),
        ("write", 0xEE091F1E),
        ("jidr-write", 0xEEE01E10),
    ):
        cases.append(executes_case(context, f"{name}.a", "A32", word, False, {}))
        cases.append(executes_case(context, f"{name}.t", "T32", word, False, {}))
    return cases


def suite_executes(context: Context) -> list[Case]:
    return (
        user_block_cases(context)
        + pair_cases(context)
        + pc_store_cases(context)
        + endian_cases(context)
        + status_cases(context)
        + status_register_cases(context)
        + zero_read_cases(context)
        + read_into_pc_cases(context)
    )


SUITES = {
    "conditional": suite_conditional,
    "measured": suite_measured,
    "executes": suite_executes,
}
