#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""What the AArch32 decoder must answer for a word, computed independently.

The C++ decoder (darwin/cpu/arm64/aarch32/decode.cpp) is checked against this
module on the stored sample words. It reads the same table model, but the row
comes from the walked decision tree's Python mirror, the operands from an
interpreter of the Decode pseudocode (a32_asl_eval.py) rather than the C++
translation, and the profile and EL0 rules are written out again here, so an
error in either implementation shows as a disagreement.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

from dataclasses import dataclass

import a32_asl as asl
import a32_asl_eval as evaluator
import a32_operand_codegen as codegen
import a32_profile_policy as policy
import a32_table_model as tm
import a32_table_render as render


FNV_OFFSET = 0xCBF29CE484222325
FNV_PRIME = 0x100000001B3


@dataclass
class Expected:
    form: str
    status: str  # ok, nop or undefined
    reason: str  # none, unallocated, unpredictable, profile or feature
    sysreg: str
    cond: int
    digest: int


class Reference:
    def __init__(self, model: tm.Model, catalog):
        self.model = model
        cache = render.tables(model)
        self.trees, self.rows = cache["trees"], cache["rows"]
        self.parsed: dict[tuple[str, str], list] = {}
        self.catalog = catalog
        self.storage = {id(m): storage_type(m.cpp) for m in model.member_list}
        self.last: evaluator.Evaluator | None = None
        self.measured = False  # the last decode ran an UNPREDICTABLE encoding by a measurement
        self.neighbour = False  # the last decode ran the word beside the one it was given

    def program_ast(self, form: tm.FormModel):
        """The form's own Decode pseudocode, parsed: forms that share an
        operand program may differ in text, and each is evaluated from its
        own."""
        encoding = form.encoding
        key = (encoding.file, encoding.psname)
        if key not in self.parsed:
            text = self.catalog.decode_text(*key)
            self.parsed[key] = asl.parse(text, strict=True)
        return self.parsed[key]

    def digest(self, ev: evaluator.Evaluator) -> int:
        values: dict[int, int] = {}
        for name, ty in ev.types.items():
            member = self.model.members[(name, codegen.kind_key(ty))]
            bits, signed = self.storage[id(member)]
            raw = ev.locals[name]
            if isinstance(raw, bool):
                number = int(raw)
            elif isinstance(raw, evaluator.Bits):
                number = raw.value
            elif isinstance(raw, str):
                number = codegen.ENUM_VALUES[ty.name].index(raw)
            else:
                number = raw
            number &= (1 << bits) - 1
            values[id(member)] = number
        words = []
        for member in self.model.member_list:
            bits, signed = self.storage[id(member)]
            number = values.get(id(member), 0)
            if signed and number >> (bits - 1) & 1:
                number -= 1 << bits
            words.append(number & 0xFFFFFFFFFFFFFFFF)
        words.append(int(ev.carry_flags))
        return fnv(words)

    def decode(self, isa: str, word: int, it_state: int, features: set[str]) -> Expected:
        self.measured = False
        self.neighbour = False
        row = render.walk_tree(self.trees, self.rows, isa, word)
        name = None if row is None else self.model.forms[row.form].name
        neighbour = measured_neighbour(isa, word, name)
        if neighbour == word:
            return self.decode_row(isa, word, row, it_state, features)
        result = self.decode_row(
            isa,
            neighbour,
            render.walk_tree(self.trees, self.rows, isa, neighbour),
            it_state,
            features,
        )
        self.measured = self.neighbour = True
        if isa == "T32" and result.status == "ok":
            # The base register becomes the PC, whose word-aligned value the
            # engines read, and nothing is written back.
            ev = self.last
            ev.locals["n"] = 15
            ev.locals["wback"] = False
            if not ev.locals["index"]:
                ev.locals["index"] = True
                ev.locals["imm32"] = evaluator.Bits(32, 0)
            result.digest = self.digest(ev)
        return result

    def decode_row(self, isa: str, word: int, row, it_state: int, features: set[str]) -> Expected:
        thumb = isa != "A32"
        if row is None:
            return Expected("Undefined", "undefined", "unallocated", "none", 14, 0)
        if row.kind == "reserved_hint":
            if reserved_hint_violation(isa, word):
                return Expected("ReservedHint", "undefined", "unpredictable", "none", 14, 0)
            return Expected("ReservedHint", "nop", "none", "none", 14, 0)
        form = self.model.forms[row.form]
        result = Expected(form.name, "undefined", "none", "none", 14, 0)
        if row.kind == "unpredictable":
            result.reason = "unpredictable"
            return result
        if form.availability == "undefined_at_el0":
            if setend_little(form.name, word) or empty_user_transfer(form.name, word):
                result.status, result.reason = "nop", "none"
                self.measured = True
                self.conditioned(result, form, word, it_state, thumb)
                return result
            result.reason = "profile"
            return result
        if form.feature is not None and form.feature not in features:
            result.reason = "feature"
            return result
        encoding = form.encoding
        if word & encoding.should_mask != encoding.should_value:
            result.reason = "unpredictable"
            return result
        fields = {f.name: (f.low, f.width) for f in encoding.fields}
        ev = evaluator.Evaluator(fields, thumb, it_state, features)
        self.last = ev
        ev.load(word, fields)
        try:
            ev.execute(self.program_ast(form))
        except evaluator.Outcome as outcome:
            if not (
                outcome.kind == "unpredictable"
                and executes_although_unpredictable(form.name, ev, word)
            ):
                mapped = {
                    "nop": ("nop", "none"),
                    "unpredictable": (
                        "undefined",
                        unpredictable_reason(form.name, features, fields, word),
                    ),
                    "feature": ("undefined", "feature"),
                    "undefined": ("undefined", "unallocated"),
                    "see": ("undefined", "unallocated"),
                }[outcome.kind]
                result.status, result.reason = mapped
                self.conditioned(result, form, word, it_state, thumb)
                return result
            self.measured = form.name in MEASURED_FORMS or form.name in CPS_A32 | CPS_T32
        sysreg = "none"
        quiet = False
        if form.check == "coprocessor":
            sysreg = coprocessor_register(form.name, word)
            if sysreg == "none":
                result.reason = "profile"
                return result
            self.measured = self.measured or sysreg == "read_zero"
            if reads_into_pc_ignored(sysreg, word) and evaluator.to_int(ev.locals["t"]) == 15:
                # A read into the PC (APSR_nzcv) changes nothing on a Cortex-A72
                sysreg = "none"
                quiet = True
                self.measured = True
        elif form.check == "apsr":
            if ev.locals.get("read_spsr") or ev.locals.get("write_spsr"):
                result.reason = "profile"
                return result
            if form.name.startswith("MSR") and msr_mask(fields, word) & 2:
                if form.name == "MSR_i_A1_AS" and evaluator.to_int(ev.locals["imm32"]) >> 9 & 1:
                    result.reason = "profile"  # the x field would write PSTATE.E
                    return result
                # A register with that bit clear writes nothing there either; the
                # engines raise the undefined instruction for a set bit at run time.
                self.measured = True
        elif form.check == "fpscr":
            if word >> 16 & 0xF != 1:
                result.reason = "profile"
                return result
        if (
            form.alu_exception_return
            and evaluator.to_int(ev.locals.get("d", 0)) == 15
            and ev.locals.get("setflags")
        ):
            result.reason = "unpredictable"
            return result
        result.status = "nop" if form.nop or quiet else "ok"
        result.reason = "none"
        result.sysreg = sysreg
        result.digest = self.digest(ev) if result.status == "ok" else 0
        self.conditioned(result, form, word, it_state, thumb)
        return result

    def operands(
        self, isa: str, word: int, it_state: int, features: set[str]
    ) -> tuple[Expected, dict[str, object]]:
        """The decode result and the Decode pseudocode's variables as Python
        values (integers, booleans and enumerator names)."""
        self.last = None
        result = self.decode(isa, word, it_state, features)
        values: dict[str, object] = {}
        if self.last is not None and result.status != "undefined":
            for name, raw in self.last.locals.items():
                if isinstance(raw, (bool, str)):
                    values[name] = raw
                elif isinstance(raw, evaluator.Bits):
                    values[name] = raw.value
                elif isinstance(raw, int):
                    values[name] = raw
        return result, values

    @staticmethod
    def conditioned(
        result: Expected, form: tm.FormModel, word: int, it_state: int, thumb: bool
    ) -> None:
        if result.status == "undefined" or not form.conditional:
            return
        if form.name in ("UDF_T1", "UDF_T2"):
            return  # undefined whatever the IT block's condition
        if form.cond_low is not None:
            result.cond = word >> form.cond_low & 0xF
        elif thumb and it_state & 0xF:
            result.cond = it_state >> 4


def unpredictable_reason(form: str, features: set[str], fields: dict, word: int) -> str:
    """The reason an operand program's UNPREDICTABLE outcome gives. VMULL
    (integer) T1 calls a missing FEAT_PMULL UNPREDICTABLE where its A1 twin
    calls it UNDEFINED, and tests the IT block first. For the polynomial
    multiply of 64-bit elements (op 1, size 2), both outcomes belong to a
    profile without the feature, so it is refused for the feature in and out of
    an IT block alike; any other UNPREDICTABLE outcome of the form keeps its
    reason (decode.cpp, unpredictable_reason)."""
    if form == "VMULL_i_T1" and "pmull" not in features:
        op = word >> fields["op"][0] & 1
        size = word >> fields["size"][0] & 3
        if op == 1 and size == 2:
            return "feature"
    return "unpredictable"


# The CPSIE and CPSID forms: CPS #mode (imod 00) never has an empty mask.
CPS_A32 = frozenset(("CPSID_A1_AS", "CPSID_A1_ASM", "CPSIE_A1_AS", "CPSIE_A1_ASM"))
CPS_T32 = frozenset(("CPSID_T2_AS", "CPSID_T2_ASM", "CPSIE_T2_AS", "CPSIE_T2_ASM"))
# Forms whose UNPREDICTABLE outcome is only the case a Cortex-A72 runs: T16 MOV
# (register) T2 of 0x0000..0x003f in an IT block, a conditional A32 CSDB, and
# CSDB, SSBB and PSSBB in an IT block.
MEASURED_FORMS = frozenset(("MOV_r_T2", "CSDB_A1", "CSDB_T1", "SSBB_T1", "PSSBB_T1"))


def empty_cps_mask(word: int, thumb: bool, it_active: bool) -> bool:
    """A CPS with A, I and F clear, the interrupt mask enabled or disabled and
    the mode field zero, outside an IT block: a Cortex-A72 runs it as a NOP.
    Its program stops before it sets the CPS operands, so the word decides."""
    imod = word >> 9 & 3 if thumb else word >> 18 & 3
    flags = word >> 5 & 7 if thumb else word >> 6 & 7
    return not it_active and imod >> 1 == 1 and flags == 0 and word & 0x1F == 0


def executes_although_unpredictable(form: str, ev, word: int) -> bool:
    """The UNPREDICTABLE encodings that execute; decode.cpp says why."""
    if form in MEASURED_FORMS:
        return True
    if form in CPS_A32 or form in CPS_T32:
        return empty_cps_mask(word, form in CPS_T32, ev.it_active)
    if form == "CMP_r_T2":
        return all(evaluator.to_int(ev.locals[name]) < 8 for name in ("n", "m"))
    if form not in ("STM_T2", "STMDB_T1", "LDM_T2", "LDMDB_T1"):
        return False
    n = evaluator.to_int(ev.locals["n"])
    registers = evaluator.to_int(ev.locals["registers"])
    if registers.bit_count() != 1 or n == 15 or registers >> 13 & 1:
        return False
    if ev.locals["wback"] and registers >> n & 1:
        return False
    pc = registers >> 15 & 1
    if form.startswith("STM"):
        return not pc
    return not (pc and ev.it_active and not ev.it_last)


def setend_little(form: str, word: int) -> bool:
    """SETEND LE with every should-be-zero bit clear, the one SETEND the profile
    runs (a NOP, in an IT block too): the endianness is already little."""
    if form == "SETEND_A1":
        return word == 0xF1010000
    return form == "SETEND_T1" and word == 0xB6500000


def user_transfer(form: str | None) -> bool:
    return form in ("LDM_u_A1_AS", "STM_u_A1_AS")


def empty_user_transfer(form: str | None, word: int) -> bool:
    """An LDM or STM of user registers with an empty list, whatever the base
    register and W: a NOP on a Cortex-A72."""
    return user_transfer(form) and word & 0xFFFF == 0


def reads_into_pc_ignored(sysreg: str, word: int) -> bool:
    """The coprocessor 15 registers a Cortex-A72 leaves the flags alone for when
    an MRC names the PC as its destination (PMUSERENR, not the Jazelle ID
    register)."""
    if sysreg == "read_zero":
        return bool(word >> 8 & 1)
    return sysreg in ("tpidruro", "tpidrurw_read", "cntfrq")


def measured_neighbour(isa: str, word: int, form: str | None) -> int:
    """The word a Cortex-A72 executes in place of one the profile or the decode
    index leaves out, or the word itself (decode.cpp, measured_neighbour): an A32
    LDM or STM of user registers with a non-empty list is the one without the S
    bit and with W clear; an A32 LDRD or STRD with P clear and W set that no row
    owns is the one with W clear; a T32 STRD (immediate) with the PC as the base
    that the index leaves out is the one with another base register, to be named
    the PC again."""
    if isa == "A32":
        if word >> 28 == 0xF:
            return word
        if form is not None:
            if user_transfer(form) and word & 0xFFFF:
                return word & ~((1 << 22) | (1 << 21))
            return word
        return word & ~(1 << 21) if word & 0x0F3000D0 == 0x002000D0 else word
    if isa == "T32" and form is None:
        half = word >> 16
        if half & 0xFE50 == 0xE840 and half & 0xF == 0xF and (half >> 8 & 1 or half >> 5 & 1):
            base = 0
            while base in (word >> 12 & 0xF, word >> 8 & 0xF):
                base += 1
            return word & ~0x000F0000 | base << 16
    return word


def reserved_hint_violation(isa: str, word: int) -> bool:
    """The should-be bits of the hint spaces that the decode index leaves out: a
    reserved hint whose SBO or SBZ bits differ is UNPREDICTABLE."""
    if isa == "A32":
        return word >> 28 != 0xF and word >> 20 & 0xFF == 0x32 and word >> 12 & 0xF != 0xF
    if isa == "T32":
        return word >> 20 == 0xF3A and (
            word >> 16 & 0xF != 0xF or bool(word >> 13 & 1) or bool(word >> 8 & 0xF)
        )
    return False


def msr_mask(fields: dict, word: int) -> int:
    low, width = fields["mask"]
    return word >> low & ((1 << width) - 1)


def coprocessor_register(form: str, word: int) -> str:
    """The register a permitted coprocessor access names."""
    read = word >> 20 & 1
    opc1 = word >> 21 & 7
    crn = word >> 16 & 0xF
    crm = word & 0xF
    opc2 = word >> 5 & 7
    kind = form.split("_")[0]
    if not word >> 8 & 1:
        # Coprocessor 14: the Jazelle ID register, which reads zero.
        jidr = kind == "MRC" and read and opc1 == 7 and crn == 0 and crm == 0 and opc2 == 0
        return "read_zero" if jidr else "none"
    if kind == "MRC" and read and opc1 == 0 and crn == 9 and crm == 14 and opc2 == 0:
        return "read_zero"  # PMUSERENR
    if kind == "MRC" and read and opc1 == 0 and crm == 0:
        return {(13, 3): "tpidruro", (13, 2): "tpidrurw_read", (14, 0): "cntfrq"}.get(
            (crn, opc2), "none"
        )
    if kind == "MCR" and not read and opc1 == 0:
        return {
            (13, 0, 2): "tpidrurw_write",
            (7, 10, 5): "cp15_dmb",
            (7, 10, 4): "cp15_dsb",
            (7, 5, 4): "cp15_isb",
        }.get((crn, crm, opc2), "none")
    if kind == "MRRC" and read and (word >> 4 & 0xF) == 1 and crm == 14:
        return "cntvct"
    return "none"


def storage_type(cpp: str) -> tuple[int, bool]:
    table = {
        "bool": (1, False),
        "std::int32_t": (32, True),
        "std::int64_t": (64, True),
        "std::uint8_t": (8, False),
        "std::uint16_t": (16, False),
        "std::uint32_t": (32, False),
        "std::uint64_t": (64, False),
    }
    return table.get(cpp, (8, False))  # enumerations are one byte


def fnv(words: list[int]) -> int:
    digest = FNV_OFFSET
    for word in words:
        for shift in range(0, 64, 8):
            digest = (digest ^ (word >> shift & 0xFF)) * FNV_PRIME & 0xFFFFFFFFFFFFFFFF
    return digest


def render_digest_header(model: tm.Model) -> str:
    """Test-support functions that hash an Operands the same way and compare
    two of them."""
    lines = [
        "// SPDX-License-Identifier: GPL-2.0-or-later",
        render.GENERATED,
        "#pragma once",
        "",
        '#include "cpu/arm64/aarch32/a32_encodings.hpp"',
        "",
        "#include <cstdint>",
        "",
        f"namespace {render.NAMESPACE} {{",
        "",
        "/* FNV-1a over every Operands member, in order, widened to 64 bits. */",
        "[[nodiscard]] inline std::uint64_t operands_digest(const Operands &ops) noexcept",
        "{",
        "\tstd::uint64_t digest = UINT64_C(0xcbf29ce484222325);",
        "\tconst auto mix = [&digest](std::uint64_t word) {",
        "\t\tfor (unsigned shift = 0; shift < 64; shift += 8)",
        "\t\t\tdigest = (digest ^ (word >> shift & 0xFF)) * UINT64_C(0x100000001b3);",
        "\t};",
    ]
    for member in model.member_list:
        lines.append(f"\tmix(static_cast<std::uint64_t>(ops.{member.name}));")
    lines += [
        "\tmix(static_cast<std::uint64_t>(ops.carry_flags));",
        "\treturn digest;",
        "}",
        "",
        "/* Whether two Operands hold the same value in every member. */",
        "[[nodiscard]] inline bool operands_equal(const Operands &a, const Operands &b) noexcept",
        "{",
    ]
    names = [member.name for member in model.member_list] + ["carry_flags"]
    for index, name in enumerate(names):
        prefix = "\treturn " if index == 0 else "\t\t&& "
        suffix = ";" if index == len(names) - 1 else ""
        lines.append(f"{prefix}a.{name} == b.{name}{suffix}")
    lines += [
        "}",
        "",
        f"}} // namespace {render.NAMESPACE}",
        "",
    ]
    return "\n".join(lines)
