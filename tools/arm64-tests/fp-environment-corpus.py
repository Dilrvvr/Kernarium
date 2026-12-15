#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Record the A64 instruction corpus's FP-environment cases natively.

The v2 JIT backend (cpu/arm64/jit/v2) holds the guest's FP environment
(FPCR, and the cumulative flags in FPSR) in the host's registers only for a
unit that has a SIMD&FP word that reads FPCR or writes FPSR, and loads the
guest's vectors alone for a unit whose words only move bits or compute in
integers. A word taken for the second kind that is the first kind runs under
the host's environment: a rounding mode, a flush or a flag is the host's, and
the guest's FPSR loses what the word raised, in a unit that nothing in the
word's own result shows. Each case is a program of five words,

    add x27, x27, #1 ; WORD ; b .+4 ; mrs x28, fpsr ; svc

so that the word runs in a unit that an integer word began, the dispatch has
not installed the guest's environment for it unless the engine knows it needs
it, and the guest's FPSR is read by the next unit, whose own environment makes
the read exact whatever the word's unit did. Every case runs under a guest
FPCR (the users group also under the default) and a vector file whose lanes
saturate (every integer width) or are floating-point corners (signalling and
quiet NaNs, infinities, denormals, the smallest normals, values that overflow,
underflow and are inexact): the registers, the vectors and the FPSR the host
leaves are the expectation. A user word that those files leave inert (the
doubling multiplies and SQABS saturate only at the minimum of their width,
SUQADD at the largest signed byte, and FCVT, FCVTZS and SCVTF need an input
that is inexact in the result) runs once more over a file of its own, so
that a wrong "free" for it shows in the status or the result.

    fp-environment-corpus.py --request fp.request
    sme_native_oracle fp.request fp.response       (on an arm64 Mac)
    fp-environment-corpus.py DUMP OUTPUT --response fp.response \\
        --response fp.response2

The input is a dump of the accepted pack; the output is it with the
arm64-fp-environment records after it, replacing any it held, which cover

- users: every lowered SIMD&FP class that reads FPCR or writes FPSR (the
  floating-point words, and the saturating integer words, SUQADD and USQADD
  among them, which set FPSR.QC), under each rounding mode and flush;
- free: a sample of the classes that do neither (bit moves, permutes, integer
  arithmetic, compares, reductions and shifts that do not saturate, the moves
  between general and vector registers, scalar copies and ADDP, the modified
  immediates, the dot products and the polynomial and cryptographic words),
  under a flushing, default-NaN, round-to-zero FPCR; and
- afp: the cases that need FEAT_AFP or FEAT_BF16, which the M1 lacks:
  FPCR.AH, FIZ and NEP over FABS, FNEG, FMOV and FCSEL (NEP keeps the
  destination's upper lanes for the scalar FABS and FNEG); the free
  sample again under FPCR.AH, NEP and FIZ, to show that none of those words
  reads them; and the BFloat16 conversions over lanes whose rounding, overflow,
  NaN and denormal handling show under each rounding mode and flush.
  --afp-request writes it, and --afp-response adds its records from a
  FEAT_AFP and FEAT_BF16 host, the M4.

The estimate words (FRECPE, FRSQRTE) are left out: their result depends on
FEAT_RPRES, which the host decides. The expectation is the host's, never an
engine's. A regeneration that leaves the request unchanged needs no host:
--carry PACK copies the records of the current pack instead. The request and
response formats are sme-native-corpus.py's, at SVL 0.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import hashlib
import importlib.util
import json
import pathlib
import sys
from dataclasses import dataclass

HERE = pathlib.Path(__file__).resolve().parent


def _load(name: str, path: pathlib.Path):
    if name in sys.modules:
        return sys.modules[name]
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


native = _load("sme_native_corpus", HERE / "sme-native-corpus.py")
corpus = native.corpus

SITE = "tools/arm64-tests/fp-environment-corpus.py"
PRODUCER = "arm64-fp-environment"
GROUPS = ("users", "free", "afp")
SVL = 0

ADD_X27_ONE = 0x9100_077B   # add x27, x27, #1
BRANCH_NEXT = 0x1400_0001   # b .+4
MRS_X28_FPSR = 0xD53B_443C  # mrs x28, fpsr

RZ = 3 << 22
FZ16 = 1 << 19
FZ = 1 << 24
DN = 1 << 25
FIZ, AH, NEP = 1 << 0, 1 << 1, 1 << 2

# The words that need nothing the host lacks beyond the base profile carry
# floating_point and advanced_simd; the extensions below add their token.
BASE = ("floating_point", "advanced_simd")
EXTENSIONS = (
    (("sdot", "udot"), "dotprod"),
    (("sqrdmlah", "sqrdmlsh"), "rdm"),
    (("fmlal", "fmlsl", "fmlal2", "fmlsl2"), "fhm"),
    (("aese", "aesd", "aesmc", "aesimc"), "aes"),
    (("sha1c", "sha1p", "sha1m", "sha1h", "sha1su0", "sha1su1"), "sha1"),
    (("sha256h", "sha256h2", "sha256su0", "sha256su1"), "sha256"),
    (("eor3", "bcax", "rax1", "xar"), "sha3"),
    (("sha512h", "sha512h2", "sha512su0", "sha512su1"), "sha512"),
)


def native_of(name: str) -> tuple[str, ...]:
    mnemonic = name.split(" ")[0].split(".")[0]
    for mnemonics, token in EXTENSIONS:
        if mnemonic in mnemonics:
            return BASE + (token,)
    return BASE


# Each word with the disassembly that names its cases.
USERS = (
    (0x1e622820, "fadd d0, d1, d2"),
    (0x1e253883, "fsub s3, s4, s5"),
    (0x1e6808e6, "fmul d6, d7, d8"),
    (0x1e6b1949, "fdiv d9, d10, d11"),
    (0x1f4e3dac, "fmadd d12, d13, d14, d15"),
    (0x1f32ce30, "fnmsub s16, s17, s18, s19"),
    (0x1e61c2b4, "fsqrt d20, d21"),
    (0x1e60c2f6, "fabs d22, d23"),
    (0x1e214338, "fneg s24, s25"),
    (0x1e7c4b7a, "fmax d26, d27, d28"),
    (0x1e3f7bdd, "fminnm s29, s30, s31"),
    (0x1e644020, "frintn d0, d1"),
    (0x1e274062, "frintx s2, s3"),
    (0x1e6240a4, "fcvt s4, d5"),
    (0x1e22c0e6, "fcvt d6, s7"),
    (0x1e23c128, "fcvt h8, s9"),
    (0x1e6e100a, "fmov d10, #1.00000000"),
    (0x1e20418b, "fmov s11, s12"),
    (0x1e612000, "fcmp d0, d1"),
    (0x1e232050, "fcmpe s2, s3"),
    (0x1e651484, "fccmp d4, d5, #0x4, ne"),
    (0x1e68bce6, "fcsel d6, d7, d8, lt"),
    (0x1e380020, "fcvtzs w0, s1"),
    (0x9e790041, "fcvtzu x1, d2"),
    (0x9e600062, "fcvtns x2, d3"),
    (0x1e220064, "scvtf s4, w3"),
    (0x9e630085, "ucvtf d5, x4"),
    (0x5ee1b8e6, "fcvtzs d6, d7"),
    (0x9e58e189, "fcvtzs x9, d12, #0x8"),
    (0x9e42c14d, "scvtf d13, x10, #0x10"),
    (0x4e22d420, "fadd.4s v0, v1, v2"),
    (0x6e65dc83, "fmul.2d v3, v4, v5"),
    (0x4e28cce6, "fmla.4s v6, v7, v8"),
    (0x4f8b1949, "fmla.4s v9, v10, v11[2]"),
    (0x6e2ed5ac, "faddp.4s v12, v13, v14"),
    (0x7e70da0f, "faddp.2d d15, v16"),
    (0x6e30fa51, "fmaxv.4s s17, v18"),
    (0x4e35e693, "fcmeq.4s v19, v20, v21"),
    (0x4ee0caf6, "fcmgt.2d v22, v23, #0.0"),
    (0x4ea1bb7a, "fcvtzs.4s v26, v27"),
    (0x4e61dbbc, "scvtf.2d v28, v29"),
    (0x0e616bfe, "fcvtn v30.2s, v31.2d"),
    (0x0e617820, "fcvtl v0.2d, v1.2s"),
    (0x4e218862, "frintn.4s v2, v3"),
    (0x4ee0f8a4, "fabs.2d v4, v5"),
    (0x4eac0d6a, "sqadd.4s v10, v11, v12"),
    (0x7e2f0dcd, "uqadd b13, b14, b15"),
    (0x6eb2b630, "sqrdmulh.4s v16, v17, v18"),
    (0x4e203820, "suqadd.16b v0, v1"),
    (0x6e203820, "usqadd.16b v0, v1"),
    (0x0e203820, "suqadd.8b v0, v1"),
    (0x5e203820, "suqadd b0, b1"),
    (0x7ee03820, "usqadd d0, d1"),
    (0x4e603820, "suqadd.8h v0, v1"),
    (0x6ea03820, "usqadd.4s v0, v1"),
    (0x4ee07820, "sqabs.2d v0, v1"),
    (0x6e207820, "sqneg.16b v0, v1"),
    (0x4e214820, "sqxtn2.16b v0, v1"),
    (0x6e214820, "uqxtn2.16b v0, v1"),
    (0x6e212820, "sqxtun2.16b v0, v1"),
    (0x4e220c20, "sqadd.16b v0, v1, v2"),
    (0x6e220c20, "uqadd.16b v0, v1, v2"),
    (0x4e222c20, "sqsub.16b v0, v1, v2"),
    (0x4e224c20, "sqshl.16b v0, v1, v2"),
    (0x6e225c20, "uqrshl.16b v0, v1, v2"),
    (0x4ea2b420, "sqdmulh.4s v0, v1, v2"),
    (0x6ea2b420, "sqrdmulh.4s v0, v1, v2"),
    (0x6e828420, "sqrdmlah.4s v0, v1, v2"),
    (0x6e828c20, "sqrdmlsh.4s v0, v1, v2"),
    (0x6f82d020, "sqrdmlah.4s v0, v1, v2[0]"),
    (0x0ea29020, "sqdmlal.2d v0, v1, v2"),
    (0x0ea2b020, "sqdmlsl.2d v0, v1, v2"),
    (0x0ea2d020, "sqdmull.2d v0, v1, v2"),
    (0x4f82b020, "sqdmull2.2d v0, v1, v2[0]"),
    (0x6f226420, "sqshlu.4s v0, v1, #0x2"),
    (0x4f227420, "sqshl.4s v0, v1, #0x2"),
    (0x2f1f8420, "sqshrun.4h v0, v1, #0x1"),
    (0x2f1f8c20, "sqrshrun.4h v0, v1, #0x1"),
    (0x0f1f9420, "sqshrn.4h v0, v1, #0x1"),
    (0x6f1f9c20, "uqrshrn2.8h v0, v1, #0x1"),
    (0x5f1f9420, "sqshrn h0, s1, #0x1"),
    (0x1e60c020, "fabs d0, d1"),
    (0x1e614020, "fneg d0, d1"),
)

FREE = (
    (0x0e000020, "tbl.8b v0, { v1 }, v0"),
    (0x0e093820, "zip1.8b v0, v1, v9"),
    (0x0e190020, "tbl.8b v0, { v1 }, v25"),
    (0x0e20b820, "abs.8b v0, v1"),
    (0x0e287c20, "saba.8b v0, v1, v8"),
    (0x0e304420, "sshl.8b v0, v1, v16"),
    (0x0e380420, "shadd.8b v0, v1, v24"),
    (0x0e39a020, "smlsl.8h v0, v1, v25"),
    (0x0e600420, "shadd.4h v0, v1, v0"),
    (0x0e617020, "sabdl.4s v0, v1, v1"),
    (0x0e695020, "sabal.4s v0, v1, v9"),
    (0x0e712020, "ssubl.4s v0, v1, v17"),
    (0x0e78bc20, "addp.4h v0, v1, v24"),
    (0x0e893820, "zip1.2s v0, v1, v9"),
    (0x0ea07420, "sabd.2s v0, v1, v0"),
    (0x0ea83020, "ssubw.2d v0, v1, v8"),
    (0x0eb01020, "saddw.2d v0, v1, v16"),
    (0x0eb1ac20, "sminp.2s v0, v1, v17"),
    (0x0eb98c20, "cmtst.2s v0, v1, v25"),
    (0x0f01e420, "movi.8b v0, #0x21"),
    (0x0f205420, "shl.2s v0, v1, #0x0"),
    (0x0f393420, "srsra.2s v0, v1, #0x7"),
    (0x0f586020, "smlsl.4s v0, v1, v8[1]"),
    (0x0f712820, "smlal.4s v0, v1, v1[7]"),
    (0x0f896020, "smlsl.2d v0, v1, v9[0]"),
    (0x0fa0a820, "smull.2d v0, v1, v0[3]"),
    (0x0fb86020, "smlsl.2d v0, v1, v24[1]"),
    (0x2e102820, "ext.8b v0, v1, v16, #0x5"),
    (0x2e208c20, "cmeq.8b v0, v1, v0"),
    (0x2e286c20, "umin.8b v0, v1, v8"),
    (0x2e305020, "uabal.8h v0, v1, v16"),
    (0x2e383020, "usubw.8h v0, v1, v24"),
    (0x2e601420, "urhadd.4h v0, v1, v0"),
    (0x2e618c20, "cmeq.4h v0, v1, v1"),
    (0x2e698420, "sub.4h v0, v1, v9"),
    (0x2e717420, "uabd.4h v0, v1, v17"),
    (0x2e796c20, "umin.4h v0, v1, v25"),
    (0x2ea10420, "uhadd.2s v0, v1, v1"),
    (0x2ea8ac20, "uminp.2s v0, v1, v8"),
    (0x2eb0a420, "umaxp.2s v0, v1, v16"),
    (0x2eb8a020, "umlsl.2d v0, v1, v24"),
    (0x2f010420, "mvni.2s v0, #0x21"),
    (0x2f195420, "sli.4h v0, v1, #0x9"),
    (0x2f394420, "sri.2s v0, v1, #0x7"),
    (0x2f512020, "umlal.4s v0, v1, v1[1]"),
    (0x2f686820, "umlsl.4s v0, v1, v8[6]"),
    (0x2f802020, "umlal.2d v0, v1, v0[0]"),
    (0x2f90a820, "umull.2d v0, v1, v16[2]"),
    (0x2fa14020, "mls.2s v0, v1, v1[1]"),
    (0x2fb1e820, "udot v0, v1, v17[3]"),
    (0x4e017020, "tbx.16b v0, { v1, v2, v3, v4 }, v1"),
    (0x4e111020, "tbx.16b v0, { v1 }, v17"),
    (0x4e201420, "srhadd.16b v0, v1, v0"),
    (0x4e217020, "sabdl2.8h v0, v1, v1"),
    (0x4e292420, "shsub.16b v0, v1, v9"),
    (0x4e30bc20, "addp.16b v0, v1, v16"),
    (0x4e387c20, "saba.16b v0, v1, v24"),
    (0x4e481820, "uzp1.8h v0, v1, v8"),
    (0x4e606820, "sadalp.4s v0, v1"),
    (0x4e682020, "ssubl2.4s v0, v1, v8"),
    (0x4e700020, "saddl2.4s v0, v1, v16"),
    (0x4e719420, "mla.8h v0, v1, v17"),
    (0x4e796c20, "smin.8h v0, v1, v25"),
    (0x4e919420, "sdot.4s v0, v1, v17"),
    (0x4ea11020, "saddw2.2d v0, v1, v1"),
    (0x4ea8a020, "smlsl2.2d v0, v1, v8"),
    (0x4eb07c20, "saba.4s v0, v1, v16"),
    (0x4eb84420, "sshl.4s v0, v1, v24"),
    (0x4ec11820, "uzp1.2d v0, v1, v1"),
    (0x4ee11c20, "orn.16b v0, v1, v1"),
    (0x4ef93420, "cmgt.2d v0, v1, v25"),
    (0x4f098420, "shrn2.16b v0, v1, #0x7"),
    (0x4f285420, "shl.4s v0, v1, #0x8"),
    (0x4f40a020, "smull2.4s v0, v1, v0[0]"),
    (0x4f511420, "ssra.2d v0, v1, #0x2f"),
    (0x4f612820, "smlal2.4s v0, v1, v1[6]"),
    (0x4f716020, "smlsl2.4s v0, v1, v1[3]"),
    (0x4f886820, "smlsl2.2d v0, v1, v8[2]"),
    (0x4f99e020, "sdot v0, v1, v25[0]"),
    (0x4fb16820, "smlsl2.2d v0, v1, v17[3]"),
    (0x5e094020, "sha256h.4s q0, q1, v9"),
    (0x5ee84420, "sshl d0, d1, d8"),
    (0x5f500420, "sshr d0, d1, #0x30"),
    (0x5f790420, "sshr d0, d1, #0x7"),
    (0x6e080820, "ext.16b v0, v1, v8, #0x1"),
    (0x6e096420, "mov.b v0[4], v1[12]"),
    (0x6e180020, "ext.16b v0, v1, v24, #0x0"),
    (0x6e195c20, "mov.b v0[12], v1[11]"),
    (0x6e213820, "shll2.8h v0, v1, #8"),
    (0x6e292020, "usubl2.8h v0, v1, v9"),
    (0x6e310020, "uaddl2.8h v0, v1, v17"),
    (0x6e38a020, "umlsl2.8h v0, v1, v24"),
    (0x6e607020, "uabdl2.4s v0, v1, v0"),
    (0x6e685020, "uabal2.4s v0, v1, v8"),
    (0x6e704020, "raddhn2.8h v0, v1, v16"),
    (0x6e783020, "usubw2.4s v0, v1, v24"),
    (0x6e989420, "udot.4s v0, v1, v24"),
    (0x6ea17420, "uabd.4s v0, v1, v1"),
    (0x6ea96c20, "umin.4s v0, v1, v9"),
    (0x6eb15420, "urshl.4s v0, v1, v17"),
    (0x6eb94420, "ushl.4s v0, v1, v25"),
    (0x6ef11c20, "bif.16b v0, v1, v17"),
    (0x6f082420, "urshr.16b v0, v1, #0x8"),
    (0x6f281420, "usra.4s v0, v1, #0x18"),
    (0x6f40a020, "umull2.4s v0, v1, v0[0]"),
    (0x6f502420, "urshr.2d v0, v1, #0x30"),
    (0x6f596020, "umlsl2.4s v0, v1, v9[1]"),
    (0x6f691420, "usra.2d v0, v1, #0x17"),
    (0x6f784820, "mls.8h v0, v1, v8[7]"),
    (0x6f88a820, "umull2.2d v0, v1, v8[2]"),
    (0x6f994020, "mls.4s v0, v1, v25[0]"),
    (0x6fa9e820, "udot v0, v1, v9[3]"),
    (0x7ee08c20, "cmeq d0, d1, d0"),
    (0x7f414420, "sri d0, d1, #0x3f"),
    (0x7f685420, "sli d0, d1, #0x28"),
    (0xce006020, "eor3.16b v0, v1, v0, v24"),
    (0xce083c20, "eor3.16b v0, v1, v8, v15"),
    (0xce101820, "eor3.16b v0, v1, v16, v6"),
    (0xce117420, "eor3.16b v0, v1, v17, v29"),
    (0xce195020, "eor3.16b v0, v1, v25, v20"),
    (0xce212c20, "bcax.16b v0, v1, v1, v11"),
    (0xce290820, "bcax.16b v0, v1, v9, v2"),
    (0xce306420, "bcax.16b v0, v1, v16, v25"),
    (0xce384020, "bcax.16b v0, v1, v24, v16"),
    (0xce618c20, "rax1.2d v0, v1, v1"),
    (0xce807820, "xar.2d v0, v1, v0, #0x1e"),
    (0xce815420, "xar.2d v0, v1, v1, #0x15"),
    (0xce883020, "xar.2d v0, v1, v8, #0xc"),
    (0xce890c20, "xar.2d v0, v1, v9, #0x3"),
    (0xce89e820, "xar.2d v0, v1, v9, #0x3a"),
    (0xce90c420, "xar.2d v0, v1, v16, #0x31"),
    (0xce91a020, "xar.2d v0, v1, v17, #0x28"),
    (0xce987c20, "xar.2d v0, v1, v24, #0x1f"),
    (0xce995820, "xar.2d v0, v1, v25, #0x16"),
    # The scalar and general-register words of the free classes: the moves
    # between general and vector registers, scalar ADDP and DUP, the
    # modified immediates, INS, UMOV and SMOV.
    (0x1e270020, "fmov s0, w1"),
    (0x1e260062, "fmov w2, s3"),
    (0x9e6700a4, "fmov d4, x5"),
    (0x9e6600e6, "fmov x6, d7"),
    (0x9eaf0128, "fmov.d v8[1], x9"),
    (0x9eae016a, "fmov.d x10, v11[1]"),
    (0x5ef1b9ac, "addp.2d d12, v13"),
    (0x2f05e54e, "movi d14, #0xff00ff00ff00ff00"),
    (0x6f02e6af, "movi.2d v15, #0xff00ff00ff00ff"),
    (0x6f03f610, "fmov.2d v16, #1.00000000"),
    (0x4f04f491, "fmov.4s v17, #-2.50000000"),
    (0x5e180672, "mov d18, v19[1]"),
    (0x5e1406b4, "mov s20, v21[2]"),
    (0x5e0706f6, "mov b22, v23[3]"),
    (0x0e073f38, "umov.b w24, v25[3]"),
    (0x4e0c2f7a, "smov.s x26, v27[1]"),
    (0x6e1807bc, "mov.d v28[1], v29[0]"),
    (0x4e0c1c3e, "mov.s v30[1], w1"),
    (0x4e040c62, "dup.4s v2, w3"),
    (0x4e0e04a4, "dup.8h v4, v5[3]"),
    (0x6f012426, "mvni.4s v6, #0x21, lsl #8"),
)


# --------------------------------------------------------------------------
# The vector files and the FPCRs


def lanes(*values: int) -> bytes:
    return b"".join(value.to_bytes(8, "little") for value in values)


# Lanes that saturate every integer width.
SATURATING = (
    (0x7FFF_FFFF_7FFF_FFFF, 0x7FFF_7FFF_7FFF_7FFF),
    (0x8000_0000_8000_0000, 0x8000_8000_8000_8000),
    (0x7F7F_7F7F_FFFF_FFFF, 0x8080_8080_0000_0001),
    (0xFFFF_FFFF_FFFF_FFFF, 0x7FFF_FFFF_FFFF_FFFF),
)

# Floating-point corners: signalling and quiet NaNs, infinities, denormals,
# the smallest normal, values that overflow and underflow under a multiply,
# values that are inexact under a sum, zeros, 2^53 and 1.0f.
CORNERS = (
    0x7FF0_0000_0000_0001, 0x7FF8_0000_0000_0000, 0x7FF0_0000_0000_0000,
    0xFFF0_0000_0000_0000, 0x0000_0000_0000_0001, 0x000F_FFFF_FFFF_FFFF,
    0x0010_0000_0000_0000, 0x3FF0_0000_0000_0000, 0x400E_0000_0000_0000,
    0xC00C_0000_0000_0000, 0x7FE0_0000_0000_0000, 0x2000_0000_0000_0000,
    0x3FF0_0000_0000_0001, 0x8000_0000_0000_0000, 0x0000_0000_0000_0000,
    0x4340_0000_3F80_0000,
)

FILLS = (
    ("saturating lanes",
     {i: lanes(*SATURATING[i % 4]) for i in range(32)}),
    ("floating-point corners",
     {i: lanes(CORNERS[(i * 5 + 1) % len(CORNERS)],
               CORNERS[(i * 3 + 7) % len(CORNERS)]) for i in range(32)}),
)



def uniform(low: int, high: int) -> dict[int, bytes]:
    """A vector file with the same 128 bits in every register."""
    return {i: lanes(low, high) for i in range(32)}


# The users group's own fills, for the words that the two above leave inert:
# a word that saturates only at the minimum of its width (the doubling
# multiplies, SQABS), at the largest signed byte (SUQADD) or converts a value
# that is inexact in its result (FCVT, FCVTZS, SCVTF) names registers that
# the per-register fills above give other lanes. Every register holds the
# lanes, so the table's register numbers do not matter. FILLS itself is the
# afp request's and stays as it is.
USER_EXTRA_FILLS = {
    "INT32_MIN lanes": uniform(0x8000_0000_8000_0000, 0x8000_0000_8000_0000),
    "INT64_MIN lanes": uniform(0x8000_0000_0000_0000, 0x8000_0000_0000_0000),
    "inexact lanes": uniform(0x3F80_0001_3F80_0001, 0x3F80_0001_3F80_0001),
    "largest signed bytes": uniform(0x7F7F_7F7F_7F7F_7F7F,
                                    0x7F7F_7F7F_7F7F_7F7F),
}
USER_EXTRA_FILL_OF = {
    0x1e23c128: "inexact lanes",          # fcvt h8, s9
    0x1e380020: "inexact lanes",          # fcvtzs w0, s1
    0x4e61dbbc: "inexact lanes",          # scvtf.2d v28, v29
    0x6eb2b630: "INT32_MIN lanes",        # sqrdmulh.4s v16, v17, v18
    0x4ea2b420: "INT32_MIN lanes",        # sqdmulh.4s v0, v1, v2
    0x6ea2b420: "INT32_MIN lanes",        # sqrdmulh.4s v0, v1, v2
    0x0ea2d020: "INT32_MIN lanes",        # sqdmull.2d v0, v1, v2
    0x4f82b020: "INT32_MIN lanes",        # sqdmull2.2d v0, v1, v2[0]
    0x4ee07820: "INT64_MIN lanes",        # sqabs.2d v0, v1
    0x5e203820: "largest signed bytes",   # suqadd b0, b1
}

USER_FPCRS = (("FPCR default", 0), ("FPCR RZ", RZ),
              ("FPCR FZ DN", FZ | DN))
FREE_FPCRS = (("FPCR RZ FZ DN", RZ | FZ | DN),)
AFP_FPCRS = (("FPCR AH", AH), ("FPCR NEP", NEP), ("FPCR FIZ", FIZ),
             ("FPCR AH NEP FIZ FZ", AH | NEP | FIZ | FZ))

# The words only a FEAT_AFP or FEAT_BF16 host runs: FABS, FNEG, FMOV and
# FCSEL, whose result FPCR.AH and NEP change, and the BFloat16 conversions.
AFP_WORDS = (
    (0x1E60_C020, "fabs d0, d1", ()),
    (0x1E61_4020, "fneg d0, d1", ()),
    (0x1E20_C020, "fabs s0, s1", ()),
    (0x1E21_4020, "fneg s0, s1", ()),
    (0x1E60_4020, "fmov d0, d1", ()),
    (0x1E62_CC20, "fcsel d0, d1, d2, gt", ()),
)
BF16_WORDS = (
    (0x1E63_4020, "bfcvt h0, s1", ("bf16",)),
    (0x0EA1_6820, "bfcvtn v0.4h, v1.4s", ("bf16",)),
)

RP, RM = 1 << 22, 2 << 22
BF16_FPCRS = (("FPCR default", 0), ("FPCR RZ", RZ), ("FPCR RP", RP),
              ("FPCR RM", RM), ("FPCR FZ DN", FZ | DN))
# Single-precision lanes whose BFloat16 conversion depends on the rounding
# mode (a tie's upper half, a value just below 1.0, a negative one), overflows
# (the largest finite value), raises Invalid Operation (a signalling NaN), keeps
# a quiet NaN's payload, or is a denormal that a flush changes.
BF16_LANES = (
    ("above half", 0x3F80_8001),
    ("overflow", 0x7F7F_FFFF),
    ("signalling NaN", 0x7F80_0001),
    ("denormal", 0x0000_0001),
    ("just below one", 0x3F7F_FFFF),
    ("quiet NaN payload", 0x7FC0_0001),
    ("negative above half", 0xBF80_8001),
    ("large denormal", 0x0040_0000),
)
BF16_FILLS = tuple(
    (f"lane 0 {name}",
     {i: b"".join(BF16_LANES[(k + lane) % len(BF16_LANES)][1]
                  .to_bytes(4, "little") for lane in range(4))
      for i in range(32)})
    for k, (name, _value) in enumerate(BF16_LANES))
# The free sample under every FPCR bit the base profile also has, and the
# FEAT_AFP controls: a word that reads none of them leaves the result the
# free group records without the controls.
FREE_AFP_FPCRS = (("FPCR RZ FZ DN AH NEP FIZ", RZ | FZ | DN | AH | NEP | FIZ),)


@dataclass
class Draft:
    group: str
    name: str
    word: int
    fpcr: int
    v: dict[int, bytes]
    native: tuple[str, ...]

    def words(self) -> tuple[int, ...]:
        return (ADD_X27_ONE, self.word, BRANCH_NEXT, MRS_X28_FPSR,
                native.SVC)

    def wire(self):
        state = native.WireState(x={18: 0}, fpcr=self.fpcr, fpsr=0,
                                 v=dict(self.v))
        return native.WireCase(words=self.words(), entry=0, state=state)


def drafts() -> tuple[Draft, ...]:
    out: list[Draft] = []
    for group, table, fpcrs in (("users", USERS, USER_FPCRS),
                                ("free", FREE, FREE_FPCRS)):
        for word, name in table:
            fills = FILLS
            if group == "users" and word in USER_EXTRA_FILL_OF:
                extra = USER_EXTRA_FILL_OF[word]
                fills = FILLS + ((extra, USER_EXTRA_FILLS[extra]),)
            for fpcr_name, fpcr in fpcrs:
                for fill_name, fill in fills:
                    out.append(Draft(group,
                                     f"{name}, {fpcr_name}, {fill_name}",
                                     word, fpcr, fill, native_of(name)))
    return tuple(out)


def afp_host_drafts() -> tuple[Draft, ...]:
    out: list[Draft] = []
    corners = FILLS[1][1]
    for word, name, extra in AFP_WORDS:
        for fpcr_name, fpcr in AFP_FPCRS:
            out.append(Draft("afp", f"{name}, {fpcr_name}", word, fpcr,
                             corners, BASE + ("afp",) + extra))
    for word, name, extra in BF16_WORDS:
        for fpcr_name, fpcr in BF16_FPCRS:
            for fill_name, fill in BF16_FILLS:
                out.append(Draft("afp", f"{name}, {fpcr_name}, {fill_name}",
                                 word, fpcr, fill, BASE + extra))
    for word, name in FREE:
        for fpcr_name, fpcr in FREE_AFP_FPCRS:
            for fill_name, fill in FILLS:
                out.append(Draft("afp", f"{name}, {fpcr_name}, {fill_name}",
                                 word, fpcr, fill,
                                 native_of(name) + ("afp",)))
    return tuple(out)


def request_bytes() -> bytes:
    return native.write_request([draft.wire() for draft in drafts()], SVL)


def afp_request_bytes() -> bytes:
    return native.write_request([draft.wire() for draft in
                                 afp_host_drafts()], SVL)


# --------------------------------------------------------------------------
# Outcomes


class Finding(Exception):
    pass


def outcome(case, result, name: str) -> dict:
    """The event, expected state and retired count the host gave a case,
    which must complete at its SVC with the status its own MRS read."""
    if result.event != "system-call":
        raise Finding(f"{name}: {result.event} (ESR {result.esr:#010x})")
    if result.pc_offset != 4 * (len(case.words) - 1):
        raise Finding(f"{name}: stopped at offset {result.pc_offset:#x}")
    initial = native.Dense.base(SVL).apply(case.state)
    final = initial.apply(result.state)
    if final.x[27] != (initial.x[27] + 1) % (1 << 64):
        raise Finding(f"{name}: the integer word did not run")
    if final.x[28] != final.fpsr:
        raise Finding(f"{name}: the status read ({final.x[28]:#x}) is not "
                      f"the FPSR ({final.fpsr:#x})")
    pc_offset = result.pc_offset + 4
    return {"event": "system-call",
            "expected": native.expected_fields(
                initial, final, corpus.CODE_BASE + pc_offset,
                corpus.CODE_BASE + case.entry),
            "retired": pc_offset // 4}


def initial_fields(draft: Draft) -> dict:
    base = native.Dense.base(SVL)
    out = {"x18": native.hex64(0)} if base.x[18] else {}
    if draft.fpcr:
        out["fpcr"] = native.hex64(draft.fpcr)
    for i, value in draft.v.items():
        if value != base.v[i]:
            out[f"v{i}"] = value.hex()
    return out


def case_skeleton(draft: Draft, program: int) -> dict:
    """The record case without what the host decides."""
    return {"name": draft.name, "program": program, "ordinals": [0, 0],
            "invalid_encoding": False, "minimization": "full",
            "native": list(draft.native), "initial": initial_fields(draft)}


def build_records(items: tuple[Draft, ...], results: list
                  ) -> tuple[list[dict], dict]:
    records: dict[str, dict] = {}
    programs: dict[str, dict[tuple[int, ...], int]] = {}
    events: dict[str, int] = {}
    findings = []
    names = [draft.name for draft in items]
    if len(set(names)) != len(names):
        raise SystemExit("fp-environment-corpus: two cases share a name")
    for draft, result in zip(items, results):
        record = records.setdefault(draft.group, {
            "record": f"{PRODUCER}/{draft.group}", "producer": PRODUCER,
            "site": SITE, "profiles": ["4k"], "options": [],
            "programs": [], "cases": []})
        index = programs.setdefault(draft.group, {})
        words = draft.words()
        if words not in index:
            index[words] = len(record["programs"])
            record["programs"].append({
                "entry": 0,
                "words": [[4 * offset, f"{word:08x}"]
                          for offset, word in enumerate(words)]})
        try:
            item = outcome(draft.wire(), result, draft.name)
        except Finding as finding:
            findings.append(str(finding))
            continue
        record["cases"].append(dict(case_skeleton(draft, index[words]),
                                    **item))
        events[item["event"]] = events.get(item["event"], 0) + 1
    if findings:
        for finding in findings:
            print(f"fp-environment-corpus: {finding}", file=sys.stderr)
        raise SystemExit(f"fp-environment-corpus: {len(findings)} cases "
                         "disagree with the program")
    ordered = [records[group] for group in GROUPS if group in records]
    return ordered, dict(sorted(events.items()))


# --------------------------------------------------------------------------
# Dumps


def script_hash() -> str:
    return hashlib.sha256(pathlib.Path(__file__).read_bytes()).hexdigest()


def read_responses(paths: list[pathlib.Path], cases: list, names: list[str]
                   ) -> list:
    responses = [path.read_bytes() for path in paths]
    first = native.read_response(responses[0], cases, SVL)[1]
    for path, response in zip(paths[1:], responses[1:]):
        if response != responses[0]:
            other = native.read_response(response, cases, SVL)[1]
            for name, one, two in zip(names, first, other):
                if one != two:
                    print(f"fp-environment-corpus: {path}: {name} differs",
                          file=sys.stderr)
            raise SystemExit("fp-environment-corpus: the responses differ")
    return first


def strip_native(lines: list[str]) -> list[str]:
    return [line for line in lines
            if json.loads(line).get("producer") != PRODUCER]


def write_dump(path: pathlib.Path, header: dict, lines: list[str],
               records: list[dict]) -> None:
    platform = corpus.feature_tokens()
    used = {token for record in records for case in record["cases"]
            for token in case["native"]}
    tokens = list(header["feature_tokens"])
    header["feature_tokens"] = tokens + [token for token in platform
                                         if token in used and
                                         token not in tokens]
    with path.open("w", encoding="utf-8") as sink:
        sink.write(json.dumps(header, sort_keys=True) + "\n")
        for line in lines:
            sink.write(line + "\n")
        for record in records:
            sink.write(json.dumps(record, sort_keys=True) + "\n")


def afp_records(options: argparse.Namespace) -> tuple[list[dict], dict]:
    items = afp_host_drafts()
    cases = [draft.wire() for draft in items]
    results = read_responses(options.afp_response, cases,
                             [draft.name for draft in items])
    for draft, result in zip(items, results):
        # FPCR.AH, FIZ and NEP are RES0 without FEAT_AFP, and the
        # BFloat16 forms UNDEFINED without FEAT_BF16.
        if result.state.fpcr != draft.fpcr or \
                result.event == "illegal-instruction":
            raise SystemExit(f"fp-environment-corpus: {draft.name}: the "
                             "response is not from a FEAT_AFP and FEAT_BF16 "
                             "host")
    records, events = build_records(items, results)
    return records, {"request_sha256":
                     hashlib.sha256(afp_request_bytes()).hexdigest(),
                     "cases": len(items), "events": events}


def append(options: argparse.Namespace) -> int:
    header, lines = native.read_dump(options.input)
    lines = strip_native(lines)
    items = drafts()
    cases = [draft.wire() for draft in items]
    results = read_responses(options.response, cases,
                             [draft.name for draft in items])
    records, events = build_records(items, results)
    meta = {"script": SITE, "sha256": script_hash(),
            "request_sha256": hashlib.sha256(request_bytes()).hexdigest(),
            "cases": len(items), "events": events}
    if options.afp_response:
        afp, meta["afp"] = afp_records(options)
        records += afp
        records.sort(key=lambda record: GROUPS.index(
            record["record"].split("/", 1)[1]))
    header["meta"]["fp_environment"] = meta
    write_dump(options.output, header, lines, records)
    print(f"appended {sum(len(record['cases']) for record in records)} "
          f"FP-environment cases in {len(records)} records")
    return 0


def carry(options: argparse.Namespace) -> int:
    header, lines = native.read_dump(options.input)
    lines = strip_native(lines)
    pack, tokens = corpus.decode_pack(options.carry.read_bytes())
    meta = pack.meta.get("fp_environment")
    if meta is None or meta["request_sha256"] != \
            hashlib.sha256(request_bytes()).hexdigest() or \
            ("afp" in meta and meta["afp"]["request_sha256"] !=
             hashlib.sha256(afp_request_bytes()).hexdigest()):
        raise SystemExit("fp-environment-corpus: the request changed since "
                         "the pack's native records; run the oracle again")
    kept = [record for record in pack.records if record.producer == PRODUCER]
    dumped = [item for item in map(json.loads,
              corpus.dump_corpus(corpus.Corpus(meta=pack.meta, blobs={},
                                               records=kept), tokens))
              if "cases" in item]
    header["meta"]["fp_environment"] = dict(meta, sha256=script_hash())
    write_dump(options.output, header, lines, dumped)
    print(f"carried {sum(len(item['cases']) for item in dumped)} "
          "FP-environment cases")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("input", type=pathlib.Path, nargs="?")
    parser.add_argument("output", type=pathlib.Path, nargs="?")
    parser.add_argument("--request", type=pathlib.Path,
                        help="write the request and exit")
    parser.add_argument("--afp-request", type=pathlib.Path,
                        help="write the FEAT_AFP and FEAT_BF16 host's "
                        "request and exit")
    parser.add_argument("--response", type=pathlib.Path, action="append",
                        default=[], help="a response to the request; "
                        "several must be identical")
    parser.add_argument("--afp-response", type=pathlib.Path,
                        action="append", default=[],
                        help="a FEAT_AFP and FEAT_BF16 host's response")
    parser.add_argument("--carry", type=pathlib.Path,
                        help="copy the records of this pack")
    options = parser.parse_args()
    if options.request is not None:
        data = request_bytes()
        options.request.write_bytes(data)
        print(f"wrote {len(drafts())} cases, {len(data)} bytes, sha256 "
              f"{hashlib.sha256(data).hexdigest()}")
        return 0
    if options.afp_request is not None:
        data = afp_request_bytes()
        options.afp_request.write_bytes(data)
        print(f"wrote {len(afp_host_drafts())} cases, {len(data)} bytes, "
              f"sha256 {hashlib.sha256(data).hexdigest()}")
        return 0
    if options.input is None or options.output is None or \
            bool(options.response) == (options.carry is not None) or \
            (options.afp_response and options.carry is not None):
        parser.error("give INPUT OUTPUT and either --response or --carry")
    return carry(options) if options.carry is not None else append(options)


if __name__ == "__main__":
    sys.exit(main())
