"""Tests for the extended census classifier, ``tools.pacstrip.census``.

Every word below was produced by the host clang's assembler on this Mac
(2026-12-13) and dumped with llvm-objdump -d (Xcode toolchain)::

    clang -c -target arm64-apple-macos14 \
        -march=armv9.4-a+sme2+sme-f64f64+sme-i16i64+mops+cssc+wfxt+ls64+bf16+i8mm \
        +fp16fml+flagm+sha3+sm4+sve2+faminmax+the+dit+sb+dotprod+rcpc+crc \
        +crypto+pauth+lse+rdm+fp16+predres+ssbs+sve2p1

A few words (bfdot/bfmmla/bfmlalb/bfmlalt, the frint32x/frint64x scalar
forms, wfet/wfit) are emitted as ``.word`` lines in the same .s file --
clang's asm parser rejects their mnemonic spellings -- and verified by
decoding them back with ``llvm-objdump -d``.  No Apple byte enters this test.
"""

from __future__ import annotations

import itertools
import random
import shutil
import struct
import subprocess
from pathlib import Path

import pytest

from tools.pacstrip.census import (
    CENSUS_CLASSES,
    CLASS_TABLE,
    TOP_BYTE_INDEX,
    TOP_BYTE_TABLE,
    classify_census,
)
from tools.pacstrip.rewrite import Category, classify_word

# The positive words of each census class: (word, instruction) pairs, as
# assembled above.  Every listed form of the class is present.
POSITIVES: dict[str, list[tuple[int, str]]] = {
    "pacga": [
        (0x9AC630A4, "pacga x4, x5, x6"),
        (0x9AC23020, "pacga x0, x1, x2"),
        (0x9ADC33BE, "pacga x30, x29, x28"),
    ],
    "fjcvtzs": [
        (0x1E7E0020, "fjcvtzs w0, d1"),
        (0x1E7E03C5, "fjcvtzs w5, d30"),
    ],
    "fcmla": [
        (0x6E82C420, "fcmla v0.4s, v1.4s, v2.4s, #0"),
        (0x6E82CC20, "fcmla v0.4s, v1.4s, v2.4s, #90"),
        (0x6E82D420, "fcmla v0.4s, v1.4s, v2.4s, #180"),
        (0x6E82DC20, "fcmla v0.4s, v1.4s, v2.4s, #270"),
        (0x2E87CCA3, "fcmla v3.2s, v5.2s, v7.2s, #90"),
        (0x2E42CC20, "fcmla v0.4h, v1.4h, v2.4h, #90"),
        (0x6E42D420, "fcmla v0.8h, v1.8h, v2.8h, #180"),
        (0x6F821020, "fcmla v0.4s, v1.4s, v2.s[0], #0"),
        (0x6F823820, "fcmla v0.4s, v1.4s, v2.s[1], #90"),
        (0x6F8978C3, "fcmla v3.4s, v6.4s, v9.s[1], #270"),
        (0x2F623020, "fcmla v0.4h, v1.4h, v2.h[1], #90"),
        (0x6F621820, "fcmla v0.8h, v1.8h, v2.h[3], #0"),
    ],
    "fcadd": [
        (0x6E82E420, "fcadd v0.4s, v1.4s, v2.4s, #90"),
        (0x6E82F420, "fcadd v0.4s, v1.4s, v2.4s, #270"),
        (0x2E87E4A3, "fcadd v3.2s, v5.2s, v7.2s, #90"),
        (0x2E42E420, "fcadd v0.4h, v1.4h, v2.4h, #90"),
        (0x6E42F420, "fcadd v0.8h, v1.8h, v2.8h, #270"),
    ],
    "cntpctss": [
        (0xD53BE0A0, "mrs x0, CNTPCTSS_EL0"),
        (0xD53BE0A9, "mrs x9, CNTPCTSS_EL0"),
    ],
    "cntvctss": [
        (0xD53BE0C1, "mrs x1, CNTVCTSS_EL0"),
        (0xD53BE0C8, "mrs x8, CNTVCTSS_EL0"),
    ],
    "sb": [
        (0xD50330FF, "sb"),
    ],
    "eor3": [
        (0xCE020C20, "eor3 v0.16b, v1.16b, v2.16b, v3.16b"),
        (0xCE0720C5, "eor3 v5.16b, v6.16b, v7.16b, v8.16b"),
    ],
    "bcax": [
        (0xCE220C20, "bcax v0.16b, v1.16b, v2.16b, v3.16b"),
        (0xCE2B3149, "bcax v9.16b, v10.16b, v11.16b, v12.16b"),
    ],
    "rax1": [
        (0xCE628C20, "rax1 v0.2d, v1.2d, v2.2d"),
        (0xCE6F8DCD, "rax1 v13.2d, v14.2d, v15.2d"),
    ],
    "xar": [
        (0xCE820420, "xar v0.2d, v1.2d, v2.2d, #1"),
        (0xCE85FC83, "xar v3.2d, v4.2d, v5.2d, #63"),
    ],
    "sha512": [
        (0xCE628020, "sha512h q0, q1, v2.2d"),
        (0xCE658083, "sha512h q3, q4, v5.2d"),
        (0xCE628420, "sha512h2 q0, q1, v2.2d"),
        (0xCE6684A4, "sha512h2 q4, q5, v6.2d"),
        (0xCEC08020, "sha512su0 v0.2d, v1.2d"),
        (0xCEC08107, "sha512su0 v7.2d, v8.2d"),
        (0xCE628820, "sha512su1 v0.2d, v1.2d, v2.2d"),
        (0xCE6B8949, "sha512su1 v9.2d, v10.2d, v11.2d"),
    ],
    "sm3": [
        (0xCE62C020, "sm3partw1 v0.4s, v1.4s, v2.4s"),
        (0xCE62C420, "sm3partw2 v0.4s, v1.4s, v2.4s"),
        (0xCE65C083, "sm3partw1 v3.4s, v4.4s, v5.4s"),
        (0xCE65C483, "sm3partw2 v3.4s, v4.4s, v5.4s"),
        (0xCE428020, "sm3tt1a v0.4s, v1.4s, v2.s[0]"),
        (0xCE45B083, "sm3tt1a v3.4s, v4.4s, v5.s[3]"),
        (0xCE429420, "sm3tt1b v0.4s, v1.4s, v2.s[1]"),
        (0xCE42A820, "sm3tt2a v0.4s, v1.4s, v2.s[2]"),
        (0xCE42BC20, "sm3tt2b v0.4s, v1.4s, v2.s[3]"),
        (0xCE420C20, "sm3ss1 v0.4s, v1.4s, v2.4s, v3.4s"),
    ],
    "sm4": [
        (0xCEC08420, "sm4e v0.4s, v1.4s"),
        (0xCEC08462, "sm4e v2.4s, v3.4s"),
        (0xCE62C820, "sm4ekey v0.4s, v1.4s, v2.4s"),
        (0xCE67C8C5, "sm4ekey v5.4s, v6.4s, v7.4s"),
    ],
    "sme_mode": [
        (0xD503477F, "smstart"),
        (0xD503437F, "smstart sm"),
        (0xD503457F, "smstart za"),
        (0xD503467F, "smstop"),
        (0xD503427F, "smstop sm"),
        (0xD503447F, "smstop za"),
        (0xD503427F, "msr SVCRSM, #0"),
        (0xD503457F, "msr SVCRZA, #1"),
        (0xD503467F, "msr SVCRSMZA, #0"),
    ],
    "sme_sysreg": [
        (0xD53B4240, "mrs x0, SVCR"),
        (0xD53BD0A5, "mrs x5, TPIDR2_EL0"),
        (0xD53812C1, "mrs x1, SMCR_EL1"),
        (0xD5381282, "mrs x2, SMPRI_EL1"),
        (0xD53900C3, "mrs x3, SMIDR_EL1"),
        (0xD53804A4, "mrs x4, ID_AA64SMFR0_EL1"),
        (0xD51BD0A0, "msr TPIDR2_EL0, x0"),
        (0xD51BD0A5, "msr TPIDR2_EL0, x5"),
        (0xD51812C1, "msr SMCR_EL1, x1"),
        (0xD5181283, "msr SMPRI_EL1, x3"),
    ],
    "sme_space": [
        (0xC00800FF, "zero { za }"),
        (0x80812000, "fmopa za0.s, p0/m, p1/m, z0.s, z1.s"),
        (0x80C56881, "fmopa za1.d, p2/m, p3/m, z4.d, z5.d"),
    ],
    "sve_space": [
        (0x04A00000, "add z0.s, z0.s, z0.s"),
        (0x043D03DF, "add z31.b, z30.b, z29.b"),
        (0x25211400, "whilelt p0.b, x0, x1"),
    ],
    "frint3264": [
        (0x1E684020, "frint32z d0, d1"),
        (0x1E284020, "frint32z s0, s1"),
        (0x1E694062, "frint64z d2, d3"),
        (0x1E294062, "frint64z s2, s3"),
        (0x4E61E820, "frint32z v0.2d, v1.2d"),
        (0x4E21F862, "frint64z v2.4s, v3.4s"),
        (0x6E61E8A4, "frint32x v4.2d, v5.2d"),
        (0x1E68C020, ".word (decodes as frint32x d0, d1)"),
        (0x1E29C020, ".word (decodes as frint64x s0, s1)"),
        (0x1E69C020, ".word (decodes as frint64x d0, d1)"),
    ],
    "bf16": [
        (0x1E634020, "bfcvt h0, s1"),
        (0x1E6340A9, ".word (decodes as bfcvt h9, s5)"),
        (0x0EA16820, "bfcvtn v0.4h, v1.4s"),
        (0x4EA16820, "bfcvtn2 v0.8h, v1.4s"),
        (0x0EA16883, "bfcvtn v3.4h, v4.4s"),
        (0x2E40FC20, ".word (decodes as bfdot.2s v0, v1, v0)"),
        (0x6E40EC20, ".word (decodes as bfmmla.4s v0, v1, v0)"),
        (0x2EC0FC20, ".word (decodes as bfmlalb.4s v0, v1, v0)"),
        (0x6EC0FC20, ".word (decodes as bfmlalt.4s v0, v1, v0)"),
    ],
    "i8mm": [
        (0x4E82A420, "smmla v0.4s, v1.16b, v2.16b"),
        (0x6E82A420, "ummla v0.4s, v1.16b, v2.16b"),
        (0x4E87ACA3, "usmmla v3.4s, v5.16b, v7.16b"),
        (0x4E829C20, "usdot v0.4s, v1.16b, v2.16b"),
    ],
    "fhm": [
        (0x4E22EC20, "fmlal v0.4s, v1.4h, v2.4h"),
        (0x6E22CC20, "fmlal2 v0.4s, v1.4h, v2.4h"),
        (0x4EA2EC20, "fmlsl v0.4s, v1.4h, v2.4h"),
        (0x6EA2CC20, "fmlsl2 v0.4s, v1.4h, v2.4h"),
        (0x4FB20020, "fmlal v0.4s, v1.4h, v2.h[3]"),
        (0x6F828020, "fmlal2 v0.4s, v1.4h, v2.h[0]"),
        (0x4FA24020, "fmlsl v0.4s, v1.4h, v2.h[2]"),
        (0x4F9700A3, "fmlal v3.4s, v5.4h, v7.h[1]"),
    ],
    "flagm": [
        (0xD500401F, "cfinv"),
        (0xBA018400, "rmif x0, #3, #0"),
        (0xBA1F8401, "rmif x0, #63, #1"),
        (0xBA0884A2, "rmif x5, #17, #2"),
        (0x3A00082D, "setf8 w1"),
        (0x3A00092D, "setf8 w9"),
        (0x3A00484D, "setf16 w2"),
        (0x3A0048ED, "setf16 w7"),
        (0xD500405F, "axflag"),
        (0xD500403F, "xaflag"),
    ],
    "cssc": [
        (0xDAC02020, "abs x0, x1"),
        (0x5AC02062, "abs w2, w3"),
        (0xDAC020A4, "abs x4, x5"),
        (0x4E205820, "cnt v0.16b, v1.16b"),
        (0x0E205820, "cnt v0.8b, v1.8b"),
        (0xDAC01862, "ctz x2, x3"),
        (0x5AC018A4, "ctz w4, w5"),
        (0x9AC26020, "smax x0, x1, x2"),
        (0x1AC56083, "smax w3, w4, w5"),
        (0x91C00C20, "smax x0, x1, #3"),
        (0x91C0FD07, "smax x7, x8, #63"),
        (0x9AC868E6, "smin x6, x7, x8"),
        (0x11C8FC41, "smin w1, w2, #63"),
        (0x9ACB6549, "umax x9, x10, x11"),
        (0x91C40083, "umax x3, x4, #0"),
        (0x1ACE6DAC, "umin w12, w13, w14"),
        (0x91CC80C5, "umin x5, x6, #32"),
    ],
    "mops": [
        (0x19000443, "cpyfp [x3]!, [x0]!, x2!"),
        (0x19400443, "cpyfm [x3]!, [x0]!, x2!"),
        (0x19800443, "cpyfe [x3]!, [x0]!, x2!"),
        (0x19050429, "cpyfp [x9]!, [x5]!, x1!"),
        (0x19003443, "cpyfpt [x3]!, [x0]!, x2!"),
        (0x19008443, "cpyfprn [x3]!, [x0]!, x2!"),
        (0x1900E443, "cpyfprtn [x3]!, [x0]!, x2!"),
        (0x1D000443, "cpyp [x3]!, [x0]!, x2!"),
        (0x1D400443, "cpym [x3]!, [x0]!, x2!"),
        (0x1D800443, "cpye [x3]!, [x0]!, x2!"),
        (0x1D008443, "cpyprn [x3]!, [x0]!, x2!"),
        (0x19C10443, "setp [x3]!, x2!, x1"),
        (0x19C14443, "setm [x3]!, x2!, x1"),
        (0x19C18443, "sete [x3]!, x2!, x1"),
        (0x19C11443, "setpt [x3]!, x2!, x1"),
        (0x19C1B443, "setetn [x3]!, x2!, x1"),
        (0x19C004A9, "setp [x9]!, x5!, x0"),
        (0x19C384E1, "sete [x1]!, x7!, x3"),
    ],
    "wfxt": [
        (0xD5031000, ".word (decodes as wfet x0)"),
        (0xD5031005, ".word (decodes as wfet x5)"),
        (0xD5031020, ".word (decodes as wfit x0)"),
        (0xD5031025, ".word (decodes as wfit x5)"),
        (0xD5031A80, ".word (decodes as msr S0_3_C1_C10_4, x0)"),
        (0xD5031AA0, ".word (decodes as msr S0_3_C1_C10_5, x0)"),
    ],
    "ls64": [
        (0xF83FD020, "ld64b x0, [x1]"),
        (0xF83F9020, "st64b x0, [x1]"),
        (0xF83F9128, "st64b x8, [x9]"),
        (0xF820B040, "st64bv x0, x0, [x2]"),
        (0xF820A040, "st64bv0 x0, x0, [x2]"),
        (0xF825B0E6, "st64bv x5, x6, [x7]"),
    ],
}

# Near neighbours an A76 executes: no class may claim them.
NEGATIVES: list[tuple[int, str]] = [
    (0xD503201F, "nop"),
    (0xD503203F, "yield"),
    (0xD503205F, "wfe"),
    (0xD503207F, "wfi"),
    (0xD503209F, "sev"),
    (0xD50320BF, "sevl"),
    (0xD5033FBF, "dmb sy"),
    (0xD5033BBF, "dmb ish"),
    (0xD5033F9F, "dsb sy"),
    (0xD503379F, "dsb nsh"),
    (0xD5033FDF, "isb"),
    (0xD50342DF, "msr daifset, #2"),
    (0xD50343FF, "msr daifclr, #3"),
    (0xD51B4220, "msr daif, x0"),
    (0xD53B4220, "mrs x0, daif"),
    (0xD53BE020, "mrs x0, CNTPCT_EL0"),
    (0xD53BE040, "mrs x0, CNTVCT_EL0"),
    (0xD53BD040, "mrs x0, TPIDR_EL0"),
    (0xD9400020, "ldapur x0, [x1]"),
    (0x99404062, "ldapur w2, [x3, #4]"),
    (0x195FF0E6, "ldapurb w6, [x7, #-1]"),
    (0xD9000020, "stlur x0, [x1]"),
    (0x19000062, "stlurb w2, [x3]"),
    (0xF8BFC020, "ldapr x0, [x1]"),
    (0xB8BFC062, "ldapr w2, [x3]"),
    (0xC89FFC20, "stlr x0, [x1]"),
    (0x4C407000, "ld1 { v0.16b }, [x0]"),
    (0x4C007000, "st1 { v0.16b }, [x0]"),
    (0x4C40A000, "ld1 { v0.16b, v1.16b }, [x0]"),
    (0x4C408000, "ld2 { v0.16b, v1.16b }, [x0]"),
    (0xF9400020, "ldr x0, [x1]"),
    (0xF8400020, "ldur x0, [x1]"),
    (0xC85F7C20, "ldxr x0, [x1]"),
    (0x1AC24020, "crc32b w0, w1, w2"),
    (0x1AC24420, "crc32h w0, w1, w2"),
    (0x1AC24820, "crc32w w0, w1, w2"),
    (0x1AC25020, "crc32cb w0, w1, w2"),
    (0x1AC25420, "crc32ch w0, w1, w2"),
    (0x1AC25820, "crc32cw w0, w1, w2"),
    (0xD65F03C0, "ret"),
    (0xD61F0000, "br x0"),
    (0xD63F0020, "blr x1"),
    (0x8B020020, "add x0, x1, x2"),
    (0xD2800020, "movz x0, #1"),
    (0x6E22DC20, "fmul v0.4s, v1.4s, v2.4s"),
    (0x4E22CC20, "fmla v0.4s, v1.4s, v2.4s"),
    (0x4EA2D420, "fsub v0.4s, v1.4s, v2.4s"),
    (0x4E22D420, "fadd v0.4s, v1.4s, v2.4s"),
    (0x6E828420, "sqrdmlah v0.4s, v1.4s, v2.4s"),
    (0x6E828C20, "sqrdmlsh v0.4s, v1.4s, v2.4s"),
    (0x4EA2B420, "sqdmulh v0.4s, v1.4s, v2.4s"),
    (0x4E829420, "sdot v0.4s, v1.16b, v2.16b"),
    (0x6E829420, "udot v0.4s, v1.16b, v2.16b"),
    (0x4FA29820, "fmul v0.4s, v1.4s, v2.s[3]"),
    (0x4FA21820, "fmla v0.4s, v1.4s, v2.s[3]"),
    (0x6F82D820, "sqrdmlah v0.4s, v1.4s, v2.s[2]"),
    (0x4E284820, "aese v0.16b, v1.16b"),
    (0x4E285820, "aesd v0.16b, v1.16b"),
    (0x4E286820, "aesmc v0.16b, v1.16b"),
    (0x4E287820, "aesimc v0.16b, v1.16b"),
    (0x5E010000, "sha1c q0, s0, v1.4s"),
    (0x5E011000, "sha1p q0, s0, v1.4s"),
    (0x5E024020, "sha256h q0, q1, v2.4s"),
    (0x5E025020, "sha256h2 q0, q1, v2.4s"),
    (0x5E282820, "sha256su0 v0.4s, v1.4s"),
    (0x5E026020, "sha256su1 v0.4s, v1.4s, v2.4s"),
    (0x1E624020, "fcvt s0, d1"),
    (0x1E22C020, "fcvt d0, s1"),
    (0x1E23C020, "fcvt h0, s1"),
    (0x1E200000, "fcvtns w0, s0"),
    (0x1E65C020, "frintz d0, d1"),
    (0x1E674020, "frintx d0, d1"),
    (0x1E664020, "frinta d0, d1"),
    (0x1E644020, "frintn d0, d1"),
    (0x1E64C020, "frintp d0, d1"),
    (0x1E654020, "frintm d0, d1"),
    (0x1E67C020, "frinti d0, d1"),
    (0xD503233F, "paciasp"),
    (0xD50323FF, "autibsp"),
]


# The words of tests/fixtures/census_a76.c compiled with
# `clang -O2 -mcpu=cortex-a76 -c` on this Mac (2026-12-13, Apple clang 21);
# its __TEXT,__text holds exactly these 154 words and none may classify.
A76_COMPILED_WORDS: list[int] = [
    0x7100045F,
    0x540003AB,
    0x528F3628,
    0x72B3C6E8,
    0x2A0203E9,
    0x7100045F,
    0x54000061,
    0xAA1F03EA,
    0x14000012,
    0xAA1F03EA,
    0x927F752B,
    0x9100042C,
    0xD503201F,
    0xD503201F,
    0xD503201F,
    0xD503201F,
    0x385FF18D,
    0x3840258E,
    0x1B087DAD,
    0x53107C0F,
    0x1B087DCE,
    0x4A4D21ED,
    0x4A0D01C0,
    0x9100094A,
    0xEB0A017F,
    0x54FFFEE1,
    0x36000089,
    0x386A6829,
    0x1B087D28,
    0x4A402100,
    0xD65F03C0,
    0xD503201F,
    0x1E22C021,
    0x1E6F1002,
    0x1F420402,
    0x1E61C043,
    0x1E611004,
    0x1E642040,
    0x1E62CC62,
    0x1E613800,
    0x90000008,
    0xFD400101,
    0x1E612800,
    0x1E601840,
    0xD65F03C0,
    0xD503201F,
    0xD503201F,
    0xD503201F,
    0x13017C08,
    0x52800AA9,
    0x4A090009,
    0x721F001F,
    0x1A890108,
    0x0B000409,
    0x7200001F,
    0x1A890500,
    0xD65F03C0,
    0xD503201F,
    0xD503201F,
    0xD503201F,
    0xA9BD57F6,
    0xA9014FF4,
    0xA9027BFD,
    0x910083FD,
    0x2A0203F5,
    0xAA0103F4,
    0xAA0003F3,
    0x93407EB6,
    0xAA1603E2,
    0x94000000,
    0x8B160268,
    0xB203C7E9,
    0xB200C129,
    0xA9002509,
    0x710006BF,
    0x540000EB,
    0x2A1503E8,
    0x710012BF,
    0x540000C2,
    0xAA1F03E9,
    0x2A1F03EA,
    0x1400002B,
    0x2A1F03EA,
    0x14000031,
    0x710082BF,
    0x54000082,
    0xAA1F03E9,
    0x2A1F03EA,
    0x14000015,
    0x927B6509,
    0x9100428A,
    0x6F00E400,
    0xAA0903EB,
    0x6F00E401,
    0xD503201F,
    0xD503201F,
    0xAD7F8D42,
    0x6E829440,
    0x6E839461,
    0xF100816B,
    0x9100814A,
    0x54FFFF61,
    0x4EA08420,
    0x4EB1B800,
    0x1E26000A,
    0xEB08013F,
    0x54000340,
    0xF27E091F,
    0x54000200,
    0xAA0903EB,
    0x6F00E400,
    0x4E041D40,
    0x927E7109,
    0xCB09016A,
    0x8B0B028B,
    0xBC404561,
    0x2F08A421,
    0x2E618020,
    0xB100114A,
    0x54FFFF81,
    0x4EB1B800,
    0x1E26000A,
    0xEB08013F,
    0x54000120,
    0xCB090108,
    0x8B090289,
    0xD503201F,
    0xD503201F,
    0x3840152B,
    0x1B0B296A,
    0xF1000508,
    0x54FFFFA1,
    0x3900026A,
    0xA9427BFD,
    0xA9414FF4,
    0xA8C357F6,
    0xD65F03C0,
    0xD503201F,
    0xD503201F,
    0xD503201F,
    0x90000008,
    0xF9400108,
    0x528C4C29,
    0x79000109,
    0x52800C69,
    0x39000909,
    0xB203C7E9,
    0xB200C129,
    0xF8003109,
    0xF800B109,
    0x528011C9,
    0x39000109,
    0xB9400100,
    0xD65F03C0,
]

# The PAC instructions: counted through rewrite.classify_word, never through
# the census table, so classify_census must return None for them.
PAC_WORDS: list[tuple[int, str]] = [
    (0xD65F0BFF, "retaa"),
    (0xD71F0801, "braa x0, x1"),
    (0xD73F0843, "blraa x2, x3"),
    (0xDAC108A4, "pacda x4, x5"),
    (0xDAC147E6, "xpacd x6"),
    (0xF8200507, "ldraa x7, [x8]"),
    (0xD503415F, "msr DIT, #1"),
    (0xD51B42A2, "msr DIT, x2"),
    (0xD503237F, "pacibsp"),
    (0xD50323FF, "autibsp"),
]

ALL_POSITIVES: list[tuple[str, int, str]] = [
    (name, word, asm) for name, entries in POSITIVES.items() for word, asm in entries
]


def test_every_class_has_two_forms() -> None:
    # sb has a single fixed encoding (no register or immediate field), so one
    # word is all the architecture offers; every other class has at least two
    # words exercising different registers, immediates or forms.
    for name in CENSUS_CLASSES:
        need = 1 if name == "sb" else 2
        assert len(POSITIVES[name]) >= need, name


@pytest.mark.parametrize("name,word,asm", ALL_POSITIVES, ids=[a for _, _, a in ALL_POSITIVES])
def test_positive_words(name: str, word: int, asm: str) -> None:
    assert classify_census(word) == name, asm


@pytest.mark.parametrize("word,asm", NEGATIVES, ids=[a for _, a in NEGATIVES])
def test_negative_words(word: int, asm: str) -> None:
    assert classify_census(word) is None, asm


@pytest.mark.parametrize("word,asm", PAC_WORDS, ids=[a for _, a in PAC_WORDS])
def test_pac_words_are_not_claimed(word: int, asm: str) -> None:
    assert classify_census(word) is None, asm
    # the rewrite classifier still owns them
    assert classify_word(word) != Category.OTHER, asm


def test_classes_are_disjoint() -> None:
    pairs = [(name, mask, value) for name, ps in CLASS_TABLE for mask, value in ps]
    for (n1, m1, v1), (n2, m2, v2) in itertools.combinations(pairs, 2):
        if n1 != n2:
            assert (v1 ^ v2) & m1 & m2 != 0, (n1, n2)


def test_top_byte_table_is_exact() -> None:
    flat = [(mask, value) for _name, ps in CLASS_TABLE for mask, value in ps]
    for top in range(256):
        want = any((top & (mask >> 24)) == (value >> 24) & (mask >> 24) for mask, value in flat)
        assert bool(TOP_BYTE_TABLE[top]) == want, hex(top)


def test_classify_and_index_match_brute_force() -> None:
    rng = random.Random(0xA76)
    words = [word for _name, word, _asm in ALL_POSITIVES]
    words += [word for word, _asm in NEGATIVES]
    words += [word for word, _asm in PAC_WORDS]
    words += A76_COMPILED_WORDS
    words += [rng.getrandbits(32) for _ in range(50000)]
    flat = [(name, mask, value) for name, ps in CLASS_TABLE for mask, value in ps]
    for word in words:
        want = next((name for name, mask, value in flat if (word & mask) == value), None)
        assert classify_census(word) == want, hex(word)
        if TOP_BYTE_TABLE[word >> 24]:
            got = next(
                (
                    name
                    for mask, value, name in TOP_BYTE_INDEX[word >> 24]
                    if (word & mask) == value
                ),
                None,
            )
        else:
            got = None
        assert got == want, hex(word)


def test_a76_compiled_words_classify_to_nothing() -> None:
    for word in A76_COMPILED_WORDS:
        assert classify_census(word) is None, hex(word)


def _macho_text_words(path: Path) -> list[int]:
    """The 32-bit words of the __TEXT,__text section of a Mach-O 64 file."""
    data = path.read_bytes()
    magic, _cputype, _cpusub, _filetype, ncmds, _sizeofcmds, _flags, _reserved = struct.unpack_from(
        "<8I", data, 0
    )
    assert magic == 0xFEEDFACF, hex(magic)
    words: list[int] = []
    off = 32
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<2I", data, off)
        if cmd == 0x19:  # LC_SEGMENT_64
            nsects = struct.unpack_from("<I", data, off + 64)[0]
            for i in range(nsects):
                sect = off + 72 + i * 80
                sectname = data[sect : sect + 16].split(b"\0")[0]
                segname = data[sect + 16 : sect + 32].split(b"\0")[0]
                if segname == b"__TEXT" and sectname == b"__text":
                    _addr, size = struct.unpack_from("<2Q", data, sect + 32)
                    offset = struct.unpack_from("<I", data, sect + 48)[0]
                    words = list(struct.unpack_from(f"<{size // 4}I", data, offset))
        off += cmdsize
    return words


def test_a76_source_recompiled_classifies_to_nothing(tmp_path: Path) -> None:
    clang = shutil.which("clang")
    if clang is None:
        pytest.skip("clang is not installed")
    src = Path(__file__).parent / "fixtures" / "census_a76.c"
    obj = tmp_path / "census_a76.o"
    subprocess.run(
        [clang, "-O2", "-mcpu=cortex-a76", "-c", str(src), "-o", str(obj)],
        check=True,
        capture_output=True,
    )
    words = _macho_text_words(obj)
    assert words, "no __text words found"
    for word in words:
        assert classify_census(word) is None, hex(word)
