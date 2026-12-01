#!/usr/bin/env python3
"""Generates tests/backend_a64_encoder_cases.inc: AArch64 encoder cases with reference words from clang.

Every case is (assembly text, C++ emitter call). The script assembles all cases in one file with clang's integrated
assembler (--target=aarch64-linux-gnu), links it with lld at address 0 (so ADRP / ADR / branch fixups resolve), cuts
the .text bytes with `zig objcopy` and writes one table entry per case with the expected words. Run it offline after
changing the case list or the encoder API; the test needs no assembler:

    python3 src/backend/a64/tools/gen_encoder_cases.py

Each case's assembly is one or more instructions separated by ';' (every A64 instruction is one word); a case's
words start at its first instruction's offset, so position-dependent forms (b, adr, adrp) are relative to the case's
own first word, as the test emits each case into a fresh Emitter whose first word is at offset 0... except ADRP,
whose page delta depends on the absolute address: the generator pads every ADRP case to a 4 KiB boundary.
"""
import os
import random
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, "..", "..", "..", ".."))
OUT = os.path.join(ROOT, "tests", "backend_a64_encoder_cases.inc")

rng = random.Random(0x5A64)
cases = []  # (asm, cpp, page_align)


def add(asm, cpp, page=False):
    cases.append((asm, cpp, page))


def xr(n, sp=False):
    if n == 31:
        return "sp" if sp else "xzr"
    return "x%d" % n


def wr(n, sp=False):
    if n == 31:
        return "wsp" if sp else "wzr"
    return "w%d" % n


def r(x, n, sp=False):
    return xr(n, sp) if x else wr(n, sp)


def b(x):
    return "true" if x else "false"


REGS = [0, 1, 7, 15, 16, 17, 25, 28, 30]
REGS_ZR = REGS + [31]


def regs3():
    return [(rng.choice(REGS), rng.choice(REGS), rng.choice(REGS)) for _ in range(3)]


SHIFTS = ["lsl", "lsr", "asr", "ror"]
SHIFT_ENUM = ["Shift::LSL", "Shift::LSR", "Shift::ASR", "Shift::ROR"]
EXTS = ["uxtb", "uxth", "uxtw", "uxtx", "sxtb", "sxth", "sxtw", "sxtx"]
EXT_ENUM = ["Ext::UXTB", "Ext::UXTH", "Ext::UXTW", "Ext::UXTX", "Ext::SXTB", "Ext::SXTH", "Ext::SXTW", "Ext::SXTX"]
CONDS = ["eq", "ne", "hs", "lo", "mi", "pl", "vs", "vc", "hi", "ls", "ge", "lt", "gt", "le"]
COND_ENUM = ["Cond::EQ", "Cond::NE", "Cond::HS", "Cond::LO", "Cond::MI", "Cond::PL", "Cond::VS", "Cond::VC",
             "Cond::HI", "Cond::LS", "Cond::GE", "Cond::LT", "Cond::GT", "Cond::LE"]

# ---------------------------------------------------------------------------------------------------- arithmetic
for x in (False, True):
    for (name, fn) in (("add", "AddImm"), ("adds", "AddsImm"), ("sub", "SubImm"), ("subs", "SubsImm")):
        for d, n in ((0, 1), (31, 31) if name in ("add", "sub") else (0, 31), (30, 17), (5, 28)):
            for imm, sh in ((0, False), (1, False), (4095, False), (0x123, True), (16, False)):
                dsp = name in ("add", "sub")
                asm = "%s %s, %s, #%d%s" % (name, r(x, d, dsp), r(x, n, True), imm, ", lsl #12" if sh else "")
                add(asm, "e.%s(%s, %d, %d, %d, %s);" % (fn, b(x), d, n, imm, b(sh)))
    for imm in (0, 7, 4095):
        add("cmp %s, #%d" % (r(x, 3), imm), "e.CmpImm(%s, 3, %d);" % (b(x), imm))
        add("cmn %s, #%d" % (r(x, 3), imm), "e.CmnImm(%s, 3, %d);" % (b(x), imm))
    for (imm, asm) in ((5, "add %s, %s, #5"), (-5, "sub %s, %s, #5"), (0x7000, "add %s, %s, #7, lsl #12"),
                       (-0x3000, "sub %s, %s, #3, lsl #12")):
        add(asm % (r(x, 2), r(x, 9)), "e.TryAddImm(%s, 2, 9, %d);" % (b(x), imm))

    for (name, fn) in (("add", "AddReg"), ("adds", "AddsReg"), ("sub", "SubReg"), ("subs", "SubsReg")):
        for (d, n, m) in regs3() + [(31, 31, 31)] if name in ("adds", "subs") else regs3():
            for si in range(3):
                amt = rng.choice([0, 1, 7, 31 if not x else 63])
                asm = "%s %s, %s, %s, %s #%d" % (name, r(x, d), r(x, n), r(x, m), SHIFTS[si], amt)
                add(asm, "e.%s(%s, %d, %d, %d, %s, %d);" % (fn, b(x), d, n, m, SHIFT_ENUM[si], amt))
    add("cmp %s, %s" % (r(x, 4), r(x, 5)), "e.CmpReg(%s, 4, 5);" % b(x))
    add("cmn %s, %s" % (r(x, 4), r(x, 5)), "e.CmnReg(%s, 4, 5);" % b(x))
    add("neg %s, %s" % (r(x, 4), r(x, 5)), "e.Neg(%s, 4, 5);" % b(x))
    add("cmp %s, %s, lsl #3" % (r(x, 4), r(x, 5)), "e.CmpReg(%s, 4, 5, Shift::LSL, 3);" % b(x))

    for (name, fn) in (("add", "AddExt"), ("adds", "AddsExt"), ("sub", "SubExt"), ("subs", "SubsExt")):
        for ei in range(8):
            for amt in (0, 2, 4):
                d = rng.choice(REGS)
                n = rng.choice(REGS + [31])
                m = rng.choice(REGS)
                if x and EXTS[ei] in ("uxtx", "sxtx"):
                    msrc = xr(m)
                elif x:
                    msrc = wr(m)
                else:
                    msrc = wr(m)
                dname = r(x, d, name in ("add", "sub"))
                asm = "%s %s, %s, %s, %s #%d" % (name, dname, r(x, n, True), msrc, EXTS[ei], amt)
                add(asm, "e.%s(%s, %d, %d, %d, %s, %d);" % (fn, b(x), d, n, m, EXT_ENUM[ei], amt))
    add("cmp %s, %s, uxtx" % ("sp", "x16") if x else "cmp wsp, w16, uxtw",
        "e.CmpExt(%s, 31, 16, %s);" % (b(x), "Ext::UXTX" if x else "Ext::UXTW"))

    for (name, fn) in (("adc", "Adc"), ("adcs", "Adcs"), ("sbc", "Sbc"), ("sbcs", "Sbcs")):
        for (d, n, m) in regs3():
            add("%s %s, %s, %s" % (name, r(x, d), r(x, n), r(x, m)), "e.%s(%s, %d, %d, %d);" % (fn, b(x), d, n, m))

# ---------------------------------------------------------------------------------------------------- logical
LOGIMM32 = [0x3FFFFFFF, 0x3FFFFFFC, 0x80000000, 0x1, 0xFFF, 0xFFFFF000, 0x0F0F0F0F, 0x55555555, 0x7FFFFFFF,
            0xFFFFFFFE, 0x00FF00FF, 0x3F, 0x1F, 0x7, 0xC0000000, 0x00000FF0, 0xF000000F]
LOGIMM64 = [0x3FFFFFFF, 0x100000000, 0x7FFFFFFFFFFFFFFF, 0xFFE0000000000000, 0x8000000000000000, 0xFFFFFFFF00000000,
            0x00000000FFFFFFFF, 0x5555555555555555, 0x0F0F0F0F0F0F0F0F, 0xFFFF0000FFFF0000, 0x3F, 0xFFFFFFFFFFFFFFFE,
            0x0000FFFFFFFFFFFF, 0x8000000000000001, 0x00FF00FF00FF00FF, 0x1000000000]
for x in (False, True):
    for (name, fn) in (("and", "AndImm"), ("orr", "OrrImm"), ("eor", "EorImm"), ("ands", "AndsImm")):
        for imm in (LOGIMM64 if x else LOGIMM32):
            d = rng.choice(REGS + ([31] if name != "ands" else []))
            n = rng.choice(REGS_ZR)
            asm = "%s %s, %s, #0x%x" % (name, r(x, d, name != "ands"), r(x, n), imm)
            add(asm, "e.%s(%s, %d, %d, 0x%xull);" % (fn, b(x), d, n, imm))
    add("tst %s, #0x%x" % (r(x, 6), 0xFFE0000000000000 if x else 0xFFFFF000),
        "e.TstImm(%s, 6, 0x%xull);" % (b(x), 0xFFE0000000000000 if x else 0xFFFFF000))
    for (name, fn) in (("and", "AndReg"), ("bic", "BicReg"), ("orr", "OrrReg"), ("orn", "OrnReg"), ("eor", "EorReg"),
                       ("eon", "EonReg"), ("ands", "AndsReg"), ("bics", "BicsReg")):
        for (d, n, m) in regs3():
            si = rng.randrange(4)
            amt = rng.choice([0, 3, 31])
            add("%s %s, %s, %s, %s #%d" % (name, r(x, d), r(x, n), r(x, m), SHIFTS[si], amt),
                "e.%s(%s, %d, %d, %d, %s, %d);" % (fn, b(x), d, n, m, SHIFT_ENUM[si], amt))
    add("mov %s, %s" % (r(x, 3), r(x, 9)), "e.Mov(%s, 3, 9);" % b(x))
    add("mvn %s, %s" % (r(x, 3), r(x, 9)), "e.Mvn(%s, 3, 9);" % b(x))
    add("tst %s, %s" % (r(x, 3), r(x, 9)), "e.TstReg(%s, 3, 9);" % b(x))
add("mov sp, x16", "e.MovSp(31, 16);")
add("mov x16, sp", "e.MovSp(16, 31);")

# ---------------------------------------------------------------------------------------------------- move wide
for x in (False, True):
    for hw in ((0, 1, 2, 3) if x else (0, 1)):
        for imm in (0, 1, 0xFFFF, 0x1234):
            for (name, fn) in (("movz", "Movz"), ("movn", "Movn"), ("movk", "Movk")):
                d = rng.choice(REGS)
                add("%s %s, #0x%x, lsl #%d" % (name, r(x, d), imm, 16 * hw),
                    "e.%s(%s, %d, 0x%x, %d);" % (fn, b(x), d, imm, hw))


def movimm32_asm(d, v):
    lo, hi = v & 0xFFFF, v >> 16
    if hi == 0:
        return "movz w%d, #0x%x" % (d, lo)
    if lo == 0:
        return "movz w%d, #0x%x, lsl #16" % (d, hi)
    if hi == 0xFFFF:
        return "movn w%d, #0x%x" % (d, (~lo) & 0xFFFF)
    if lo == 0xFFFF:
        return "movn w%d, #0x%x, lsl #16" % (d, (~hi) & 0xFFFF)
    if v in LOGIMM32 or v in (0x0F0F0F0F, 0x55555555, 0xAAAAAAAA):
        return "orr w%d, wzr, #0x%x" % (d, v)
    return "movz w%d, #0x%x; movk w%d, #0x%x, lsl #16" % (d, lo, d, hi)


for v in (0, 1, 0xFFFF, 0x10000, 0xFFFF0000, 0xFFFFFFFF, 0xFFFF1234, 0x1234FFFF, 0x12345678, 0x80003000, 0x3FFFFFFC,
          0x55555555, 0xFFFFFFFC, 0x7FFFFFFF, 0x80000000):
    d = rng.choice(REGS)
    add(movimm32_asm(d, v), "e.MovImm32(%d, 0x%xu);" % (d, v))
for v in (0x123456789ABCDEF0, 0xFFFFFFFF12345678, 0x0000123400005678, 0xFFFF0000FFFF1234):
    d = rng.choice(REGS)
    parts = [(v >> (16 * i)) & 0xFFFF for i in range(4)]
    zeros = parts.count(0)
    ones = parts.count(0xFFFF)
    use_not = ones > zeros
    skip = 0xFFFF if use_not else 0
    seq = []
    for i, h in enumerate(parts):
        if h == skip:
            continue
        if not seq:
            seq.append(("movn x%d, #0x%x, lsl #%d" % (d, (~h) & 0xFFFF, 16 * i)) if use_not else
                       ("movz x%d, #0x%x, lsl #%d" % (d, h, 16 * i)))
        else:
            seq.append("movk x%d, #0x%x, lsl #%d" % (d, h, 16 * i))
    add("; ".join(seq), "e.MovImm64(%d, 0x%xull);" % (d, v))
add("orr x3, xzr, #0x5555555555555555", "e.MovImm64(3, 0x5555555555555555ull);")
add("orr x3, xzr, #0x100000000", "e.MovImm64(3, 0x100000000ull);")
v = 0x00007F1234567890
add("movz x9, #0x7890; movk x9, #0x3456, lsl #16; movk x9, #0x7f12, lsl #32; movk x9, #0x0, lsl #48",
    "e.MovImm64Fixed(9, 0x%xull);" % v)

# ---------------------------------------------------------------------------------------------------- bitfield
for x in (False, True):
    size = 64 if x else 32
    for (name, fn) in (("sbfm", "Sbfm"), ("bfm", "Bfm"), ("ubfm", "Ubfm")):
        for _ in range(4):
            d, n = rng.choice(REGS), rng.choice(REGS_ZR)
            immr, imms = rng.randrange(size), rng.randrange(size)
            add("%s %s, %s, #%d, #%d" % (name, r(x, d), r(x, n), immr, imms),
                "e.%s(%s, %d, %d, %d, %d);" % (fn, b(x), d, n, immr, imms))
    for sh in (0, 1, 12, size - 1):
        for (name, fn) in (("lsl", "LslImm"), ("lsr", "LsrImm"), ("asr", "AsrImm"), ("ror", "RorImm")):
            d, n = rng.choice(REGS), rng.choice(REGS)
            add("%s %s, %s, #%d" % (name, r(x, d), r(x, n), sh), "e.%s(%s, %d, %d, %d);" % (fn, b(x), d, n, sh))
    for (lsb, width) in ((0, 1), (1, 1), (6, 26), (size - 1, 1), (0, size - 1), (3, 8)):
        for (name, fn) in (("ubfx", "Ubfx"), ("sbfx", "Sbfx"), ("bfi", "Bfi"), ("bfxil", "Bfxil"), ("ubfiz", "Ubfiz")):
            d, n = rng.choice(REGS), rng.choice(REGS)
            add("%s %s, %s, #%d, #%d" % (name, r(x, d), r(x, n), lsb, width),
                "e.%s(%s, %d, %d, %d, %d);" % (fn, b(x), d, n, lsb, width))
    for _ in range(3):
        d, n, m = rng.choice(REGS), rng.choice(REGS), rng.choice(REGS)
        lsb = rng.randrange(size)
        add("extr %s, %s, %s, #%d" % (r(x, d), r(x, n), r(x, m), lsb), "e.Extr(%s, %d, %d, %d, %d);" % (b(x), d, n, m, lsb))
    add("sxtb %s, w5" % r(x, 4), "e.Sxtb(%s, 4, 5);" % b(x))
    add("sxth %s, w5" % r(x, 4), "e.Sxth(%s, 4, 5);" % b(x))
    for (name, fn) in (("lsl", "Lslv"), ("lsr", "Lsrv"), ("asr", "Asrv"), ("ror", "Rorv"), ("udiv", "Udiv"),
                       ("sdiv", "Sdiv")):
        for (d, n, m) in regs3():
            add("%s %s, %s, %s" % (name, r(x, d), r(x, n), r(x, m)), "e.%s(%s, %d, %d, %d);" % (fn, b(x), d, n, m))
add("sxtw x4, w5", "e.Sxtw(4, 5);")
add("uxtb w4, w5", "e.Uxtb(4, 5);")
add("uxth w4, w5", "e.Uxth(4, 5);")

# ---------------------------------------------------------------------------------------------------- multiply
for x in (False, True):
    for (d, n, m) in regs3():
        a = rng.choice(REGS)
        add("madd %s, %s, %s, %s" % (r(x, d), r(x, n), r(x, m), r(x, a)), "e.Madd(%s, %d, %d, %d, %d);" % (b(x), d, n, m, a))
        add("msub %s, %s, %s, %s" % (r(x, d), r(x, n), r(x, m), r(x, a)), "e.Msub(%s, %d, %d, %d, %d);" % (b(x), d, n, m, a))
        add("mul %s, %s, %s" % (r(x, d), r(x, n), r(x, m)), "e.Mul(%s, %d, %d, %d);" % (b(x), d, n, m))
        add("mneg %s, %s, %s" % (r(x, d), r(x, n), r(x, m)), "e.Mneg(%s, %d, %d, %d);" % (b(x), d, n, m))
for (d, n, m) in regs3():
    a = rng.choice(REGS)
    add("smaddl x%d, w%d, w%d, x%d" % (d, n, m, a), "e.Smaddl(%d, %d, %d, %d);" % (d, n, m, a))
    add("umaddl x%d, w%d, w%d, x%d" % (d, n, m, a), "e.Umaddl(%d, %d, %d, %d);" % (d, n, m, a))
    add("smull x%d, w%d, w%d" % (d, n, m), "e.Smull(%d, %d, %d);" % (d, n, m))
    add("umull x%d, w%d, w%d" % (d, n, m), "e.Umull(%d, %d, %d);" % (d, n, m))
    add("smulh x%d, x%d, x%d" % (d, n, m), "e.Smulh(%d, %d, %d);" % (d, n, m))
    add("umulh x%d, x%d, x%d" % (d, n, m), "e.Umulh(%d, %d, %d);" % (d, n, m))

# ---------------------------------------------------------------------------------------------------- one-source
for x in (False, True):
    for (name, fn) in (("clz", "Clz"), ("cls", "Cls"), ("rbit", "Rbit"), ("rev", "Rev"), ("rev16", "Rev16")):
        for _ in range(2):
            d, n = rng.choice(REGS), rng.choice(REGS)
            add("%s %s, %s" % (name, r(x, d), r(x, n)), "e.%s(%s, %d, %d);" % (fn, b(x), d, n))
add("rev32 x3, x4", "e.Rev32(3, 4);")

# ---------------------------------------------------------------------------------------------------- conditional
for x in (False, True):
    for ci in range(14):
        d, n, m = rng.choice(REGS), rng.choice(REGS_ZR), rng.choice(REGS_ZR)
        for (name, fn) in (("csel", "Csel"), ("csinc", "Csinc"), ("csinv", "Csinv"), ("csneg", "Csneg")):
            add("%s %s, %s, %s, %s" % (name, r(x, d), r(x, n), r(x, m), CONDS[ci]),
                "e.%s(%s, %d, %d, %d, %s);" % (fn, b(x), d, n, m, COND_ENUM[ci]))
        add("cset %s, %s" % (r(x, d), CONDS[ci]), "e.Cset(%s, %d, %s);" % (b(x), d, COND_ENUM[ci]))
        add("csetm %s, %s" % (r(x, d), CONDS[ci]), "e.Csetm(%s, %d, %s);" % (b(x), d, COND_ENUM[ci]))
        add("cinc %s, %s, %s" % (r(x, d), r(x, n if n != 31 else 2), CONDS[ci]),
            "e.Cinc(%s, %d, %d, %s);" % (b(x), d, n if n != 31 else 2, COND_ENUM[ci]))
        imm = rng.randrange(32)
        nzcv = rng.randrange(16)
        add("ccmp %s, #%d, #%d, %s" % (r(x, n if n != 31 else 3), imm, nzcv, CONDS[ci]),
            "e.CcmpImm(%s, %d, %d, %d, %s);" % (b(x), n if n != 31 else 3, imm, nzcv, COND_ENUM[ci]))
        add("ccmn %s, #%d, #%d, %s" % (r(x, n if n != 31 else 3), imm, nzcv, CONDS[ci]),
            "e.CcmnImm(%s, %d, %d, %d, %s);" % (b(x), n if n != 31 else 3, imm, nzcv, COND_ENUM[ci]))
        add("ccmp %s, %s, #%d, %s" % (r(x, 4), r(x, m), nzcv, CONDS[ci]),
            "e.CcmpReg(%s, 4, %d, %d, %s);" % (b(x), m, nzcv, COND_ENUM[ci]))
        add("ccmn %s, %s, #%d, %s" % (r(x, 4), r(x, m), nzcv, CONDS[ci]),
            "e.CcmnReg(%s, 4, %d, %d, %s);" % (b(x), m, nzcv, COND_ENUM[ci]))

# ---------------------------------------------------------------------------------------------------- loads / stores
LSOPS = [  # (enum, mnemonic, kind: x / w / s / d / q register file, size log2)
    ("STRB", "strb", "w", 0), ("LDRB", "ldrb", "w", 0), ("LDRSB_W", "ldrsb", "w", 0), ("LDRSB_X", "ldrsb", "x", 0),
    ("STRH", "strh", "w", 1), ("LDRH", "ldrh", "w", 1), ("LDRSH_W", "ldrsh", "w", 1), ("LDRSH_X", "ldrsh", "x", 1),
    ("STR_W", "str", "w", 2), ("LDR_W", "ldr", "w", 2), ("LDRSW", "ldrsw", "x", 2),
    ("STR_X", "str", "x", 3), ("LDR_X", "ldr", "x", 3),
    ("STR_S", "str", "s", 2), ("LDR_S", "ldr", "s", 2), ("STR_D", "str", "d", 3), ("LDR_D", "ldr", "d", 3),
    ("STR_Q", "str", "q", 4), ("LDR_Q", "ldr", "q", 4),
]
UNSCALED = {"str": "stur", "ldr": "ldur", "strb": "sturb", "ldrb": "ldurb", "ldrsb": "ldursb", "strh": "sturh",
            "ldrh": "ldurh", "ldrsh": "ldursh", "ldrsw": "ldursw"}


def tname(kind, t):
    if kind == "x":
        return xr(t)
    if kind == "w":
        return wr(t)
    return "%s%d" % (kind, t)


for (enum, mn, kind, sz) in LSOPS:
    for _ in range(3):
        t = rng.choice(REGS_ZR if kind in "xw" else [0, 1, 8, 15, 31])
        n = rng.choice([0, 7, 27, 28, 31])
        off = rng.randrange(4096) << sz
        add("%s %s, [%s, #%d]" % (mn, tname(kind, t), xr(n, True), off), "e.LdSt(LS::%s, %d, %d, %du);" % (enum, t, n, off))
    t = 3
    add("%s %s, [x27, #%d]" % (mn, tname(kind, t), 4095 << sz), "e.LdSt(LS::%s, 3, 27, %du);" % (enum, 4095 << sz))
    for off in (-256, -1, 0, 255, 17):
        add("%s %s, [x9, #%d]" % (UNSCALED[mn], tname(kind, t), off), "e.LdStUnscaled(LS::%s, 3, 9, %d);" % (enum, off))
    for off in (-256, -16, 8, 255):
        add("%s %s, [sp, #%d]!" % (mn, tname(kind, t), off), "e.LdStPre(LS::%s, 3, 31, %d);" % (enum, off))
        add("%s %s, [x5], #%d" % (mn, tname(kind, t), off), "e.LdStPost(LS::%s, 3, 5, %d);" % (enum, off))
    for (ext, eenum) in (("lsl", "Ext::UXTX"), ("uxtw", "Ext::UXTW"), ("sxtw", "Ext::SXTW"), ("sxtx", "Ext::SXTX")):
        for shift in (False, True):
            m = rng.choice(REGS)
            msrc = xr(m) if ext in ("lsl", "sxtx") else wr(m)
            amount = (" #%d" % sz) if shift else (" #0" if (ext != "lsl" and False) else "")
            if ext == "lsl" and not shift:
                asm = "%s %s, [x25, %s]" % (mn, tname(kind, t), msrc)
            elif not shift:
                asm = "%s %s, [x25, %s, %s]" % (mn, tname(kind, t), msrc, ext)
            else:
                asm = "%s %s, [x25, %s, %s #%d]" % (mn, tname(kind, t), msrc, ext, sz)
            add(asm, "e.LdStReg(LS::%s, 3, 25, %d, %s, %s);" % (enum, m, eenum, b(shift)))
# TryLdStOffset picks the form
add("ldr x1, [x27, #0x390]", "e.TryLdStOffset(LS::LDR_X, 1, 27, 0x390);")
add("ldur x1, [x27, #-8]", "e.TryLdStOffset(LS::LDR_X, 1, 27, -8);")
add("ldur w1, [x27, #3]", "e.TryLdStOffset(LS::LDR_W, 1, 27, 3);")

LSPOPS = [("STP_W", "stp", "w", 2), ("LDP_W", "ldp", "w", 2), ("STP_X", "stp", "x", 3), ("LDP_X", "ldp", "x", 3),
          ("STP_S", "stp", "s", 2), ("LDP_S", "ldp", "s", 2), ("STP_D", "stp", "d", 3), ("LDP_D", "ldp", "d", 3),
          ("STP_Q", "stp", "q", 4), ("LDP_Q", "ldp", "q", 4)]
for (enum, mn, kind, sz) in LSPOPS:
    for (idx, ienum) in (("off", "Index::Offset"), ("pre", "Index::Pre"), ("post", "Index::Post")):
        for off in (-64 << sz, 0, 63 << sz, 1 << sz):
            t1, t2 = rng.choice([0, 17, 19, 29]), rng.choice([1, 8, 30, 21])
            n = rng.choice([31, 27, 3])
            a1, a2 = tname(kind, t1), tname(kind, t2)
            if idx == "off":
                asm = "%s %s, %s, [%s, #%d]" % (mn, a1, a2, xr(n, True), off)
            elif idx == "pre":
                asm = "%s %s, %s, [%s, #%d]!" % (mn, a1, a2, xr(n, True), off)
            else:
                asm = "%s %s, %s, [%s], #%d" % (mn, a1, a2, xr(n, True), off)
            add(asm, "e.LdStPair(LSP::%s, %d, %d, %d, %d, %s);" % (enum, t1, t2, n, off, ienum))
for x in (False, True):
    add("ldar %s, [x3]" % r(x, 5), "e.Ldar(%s, 5, 3);" % b(x))
    add("stlr %s, [sp]" % r(x, 5), "e.Stlr(%s, 5, 31);" % b(x))

# ---------------------------------------------------------------------------------------------------- branches
for off in (0, 4, -4, 0x1000, -0x8000000, 0x7FFFFFC):
    add("b .%+d" % off, "e.BRel(%d);" % off)
    add("bl .%+d" % off, "e.BlRel(%d);" % off)
for ci in range(14):
    off = rng.choice([8, -8, 0xFFFFC, -0x100000])
    add("b.%s .%+d" % (CONDS[ci], off), "e.BCondRel(%s, %d);" % (COND_ENUM[ci], off))
for off in (0, 8, -0x100000, 0xFFFFF):
    add("adr x5, .%+d" % off, "e.AdrRel(5, %d);" % off)
for pages in (0, 1, -1, 0x7FFFF, -0x100000, 123):
    add("adrp x7, .%+d" % (pages * 4096), "e.Adrp(7, %d);" % pages, page=True)
for n in (0, 16, 30):
    add("br x%d" % n, "e.Br(%d);" % n)
    add("blr x%d" % n, "e.Blr(%d);" % n)
add("ret", "e.Ret();")
add("ret x3", "e.Ret(3);")
# label forms (forward and backward), resolved by Finish()
add("b .+8; nop", "{ Label l = e.NewLabel(); e.B(l); e.Nop(); e.Bind(l); }")
add("nop; b .-4", "{ Label l = e.NewLabel(); e.Bind(l); e.Nop(); e.B(l); }")
add("bl .+4", "{ Label l = e.NewLabel(); e.Bl(l); e.Bind(l); }")
add("b.ge .+12; nop; nop", "{ Label l = e.NewLabel(); e.BCond(Cond::GE, l); e.Nop(); e.Nop(); e.Bind(l); }")
add("cbz w3, .+8; nop", "{ Label l = e.NewLabel(); e.Cbz(false, 3, l); e.Nop(); e.Bind(l); }")
add("cbnz x17, .+8; nop", "{ Label l = e.NewLabel(); e.Cbnz(true, 17, l); e.Nop(); e.Bind(l); }")
add("nop; cbz x0, .-4", "{ Label l = e.NewLabel(); e.Bind(l); e.Nop(); e.Cbz(true, 0, l); }")
add("tbz w3, #5, .+8; nop", "{ Label l = e.NewLabel(); e.Tbz(3, 5, l); e.Nop(); e.Bind(l); }")
add("tbnz x9, #59, .+8; nop", "{ Label l = e.NewLabel(); e.Tbnz(9, 59, l); e.Nop(); e.Bind(l); }")
add("nop; tbnz w9, #30, .-4", "{ Label l = e.NewLabel(); e.Bind(l); e.Nop(); e.Tbnz(9, 30, l); }")
add("adr x2, .+8; nop", "{ Label l = e.NewLabel(); e.Adr(2, l); e.Nop(); e.Bind(l); }")
add("nop; nop; adr x2, .-8", "{ Label l = e.NewLabel(); e.Bind(l); e.Nop(); e.Nop(); e.Adr(2, l); }")

# ---------------------------------------------------------------------------------------------------- floating point
FS = [("s", "FSize::S"), ("d", "FSize::D")]
FREGS = [0, 1, 7, 8, 15, 16, 28, 31]
for (p, fs) in FS:
    for (name, fn) in (("fadd", "Fadd"), ("fsub", "Fsub"), ("fmul", "Fmul"), ("fdiv", "Fdiv"), ("fnmul", "Fnmul"),
                       ("fmax", "Fmax"), ("fmin", "Fmin")):
        for _ in range(2):
            d, n, m = rng.choice(FREGS), rng.choice(FREGS), rng.choice(FREGS)
            add("%s %s%d, %s%d, %s%d" % (name, p, d, p, n, p, m), "e.%s(%s, %d, %d, %d);" % (fn, fs, d, n, m))
    for (name, fn) in (("fmadd", "Fmadd"), ("fmsub", "Fmsub"), ("fnmadd", "Fnmadd"), ("fnmsub", "Fnmsub")):
        for _ in range(2):
            d, n, m, a = (rng.choice(FREGS) for _ in range(4))
            add("%s %s%d, %s%d, %s%d, %s%d" % (name, p, d, p, n, p, m, p, a),
                "e.%s(%s, %d, %d, %d, %d);" % (fn, fs, d, n, m, a))
    for (name, fn) in (("fmov", "FmovReg"), ("fneg", "Fneg"), ("fabs", "Fabs"), ("fsqrt", "Fsqrt")):
        d, n = rng.choice(FREGS), rng.choice(FREGS)
        add("%s %s%d, %s%d" % (name, p, d, p, n), "e.%s(%s, %d, %d);" % (fn, fs, d, n))
    for _ in range(2):
        n, m = rng.choice(FREGS), rng.choice(FREGS)
        add("fcmp %s%d, %s%d" % (p, n, p, m), "e.Fcmp(%s, %d, %d);" % (fs, n, m))
        add("fcmpe %s%d, %s%d" % (p, n, p, m), "e.Fcmpe(%s, %d, %d);" % (fs, n, m))
        add("fcmp %s%d, #0.0" % (p, n), "e.FcmpZero(%s, %d);" % (fs, n))
    for ci in range(14):
        d, n, m = rng.choice(FREGS), rng.choice(FREGS), rng.choice(FREGS)
        add("fcsel %s%d, %s%d, %s%d, %s" % (p, d, p, n, p, m, CONDS[ci]),
            "e.Fcsel(%s, %d, %d, %d, %s);" % (fs, d, n, m, COND_ENUM[ci]))
    for x in (False, True):
        g = r(x, 5)
        add("fcvtzs %s, %s3" % (g, p), "e.Fcvtzs(%s, %s, 5, 3);" % (b(x), fs))
        add("fcvtzu %s, %s3" % (g, p), "e.Fcvtzu(%s, %s, 5, 3);" % (b(x), fs))
        add("scvtf %s3, %s" % (p, g), "e.Scvtf(%s, %s, 3, 5);" % (b(x), fs))
        add("ucvtf %s3, %s" % (p, g), "e.Ucvtf(%s, %s, 3, 5);" % (b(x), fs))
    add("fmov %s2, #1.0" % p, "e.FmovImm(%s, 2, 0x70);" % fs)
    add("fmov %s2, #-2.0" % p, "e.FmovImm(%s, 2, 0x80);" % fs)
add("fmov w3, s4", "e.FmovToGpr(FSize::S, 3, 4);")
add("fmov x3, d4", "e.FmovToGpr(FSize::D, 3, 4);")
add("fmov s3, w4", "e.FmovFromGpr(FSize::S, 3, 4);")
add("fmov d3, x4", "e.FmovFromGpr(FSize::D, 3, 4);")
add("fmov d31, xzr", "e.FmovFromGpr(FSize::D, 31, 31);")
add("fmov x3, v4.d[1]", "e.FmovToGprHigh(3, 4);")
add("fmov v3.d[1], x4", "e.FmovFromGprHigh(3, 4);")
add("fcvt d1, s2", "e.FcvtDS(1, 2);")
add("fcvt s1, d2", "e.FcvtSD(1, 2);")
add("fcvt d31, s30", "e.FcvtDS(31, 30);")

# ---------------------------------------------------------------------------------------------------- SIMD
for _ in range(3):
    d, n, m = rng.choice(FREGS), rng.choice(FREGS), rng.choice(FREGS)
    add("mov v%d.16b, v%d.16b" % (d, n), "e.MovV(%d, %d);" % (d, n))
    for (name, fn) in (("zip1", "Zip1D"), ("zip2", "Zip2D"), ("fadd", "Fadd2D"), ("fsub", "Fsub2D"),
                       ("fmul", "Fmul2D"), ("fdiv", "Fdiv2D"), ("fcmeq", "Fcmeq2D")):
        add("%s v%d.2d, v%d.2d, v%d.2d" % (name, d, n, m), "e.%s(%d, %d, %d);" % (fn, d, n, m))
    for (name, fn) in (("and", "And16B"), ("orr", "Orr16B"), ("eor", "Eor16B"), ("bsl", "Bsl16B"), ("bit", "Bit16B"),
                       ("bif", "Bif16B")):
        add("%s v%d.16b, v%d.16b, v%d.16b" % (name, d, n, m), "e.%s(%d, %d, %d);" % (fn, d, n, m))
    for imm in (0, 8, 15):
        add("ext v%d.16b, v%d.16b, v%d.16b, #%d" % (d, n, m, imm), "e.Ext16B(%d, %d, %d, %d);" % (d, n, m, imm))
    add("fneg v%d.2d, v%d.2d" % (d, n), "e.Fneg2D(%d, %d);" % (d, n))
    add("fabs v%d.2d, v%d.2d" % (d, n), "e.Fabs2D(%d, %d);" % (d, n))
    add("fcmge v%d.2d, v%d.2d, #0.0" % (d, n), "e.Fcmge2DZero(%d, %d);" % (d, n))
    add("fcvtl v%d.2d, v%d.2s" % (d, n), "e.Fcvtl2D(%d, %d);" % (d, n))
    add("fcvtn v%d.2s, v%d.2d" % (d, n), "e.Fcvtn2S(%d, %d);" % (d, n))
    add("movi v%d.2d, #0" % d, "e.Movi2DZero(%d);" % d)
    add("dup v%d.2d, x%d" % (d, n if n != 31 else 3), "e.DupDFromGpr(%d, %d);" % (d, n if n != 31 else 3))
for di in (0, 1):
    for ni in (0, 1):
        add("mov v3.d[%d], v28.d[%d]" % (di, ni), "e.InsD(3, %d, 28, %d);" % (di, ni))
    add("mov v3.d[%d], x9" % di, "e.InsDFromGpr(3, %d, 9);" % di)
    add("mov x9, v3.d[%d]" % di, "e.UmovD(9, 3, %d);" % di)
    add("dup v4.2d, v5.d[%d]" % di, "e.DupD(4, 5, %d);" % di)
    add("mov d4, v5.d[%d]" % di, "e.DupDScalar(4, 5, %d);" % di)

# ---------------------------------------------------------------------------------------------------- system
add("mrs x3, fpcr", "e.MrsFpcr(3);")
add("msr fpcr, x3", "e.MsrFpcr(3);")
add("mrs x3, fpsr", "e.MrsFpsr(3);")
add("msr fpsr, x3", "e.MsrFpsr(3);")
add("dmb ish", "e.Dmb(0xB);")
add("dmb ishst", "e.Dmb(0xA);")
add("dsb ish", "e.Dsb(0xB);")
add("dsb sy", "e.Dsb(0xF);")
add("isb", "e.Isb();")
add("brk #0", "e.Brk(0);")
add("brk #0x3e8", "e.Brk(0x3E8);")
add("nop", "e.Nop();")


def main():
    clang = shutil.which("clang")
    zig = shutil.which("zig")
    if not clang or not zig:
        sys.exit("needs clang and zig on PATH")
    lines = [".text", ".globl _start", "_start:"]
    layout = []  # (case index, word offset, word count)
    word = 0
    for i, (asm, cpp, page) in enumerate(cases):
        if page and word % 1024:
            pad = 1024 - word % 1024
            lines.append("    .rept %d\n    nop\n    .endr" % pad)
            word += pad
        insts = [s.strip() for s in asm.split(";")]
        layout.append((i, word, len(insts)))
        for s in insts:
            lines.append("    " + s)
        word += len(insts)
    with tempfile.TemporaryDirectory() as tmp:
        src = os.path.join(tmp, "cases.s")
        obj = os.path.join(tmp, "cases.o")
        elf = os.path.join(tmp, "cases.elf")
        binf = os.path.join(tmp, "cases.bin")
        with open(src, "w") as fh:
            fh.write("\n".join(lines) + "\n")
        subprocess.check_call([clang, "--target=aarch64-linux-gnu", "-c", src, "-o", obj])
        subprocess.check_call([clang, "--target=aarch64-linux-gnu", "-nostdlib", "-fuse-ld=lld", "-static",
                               "-Wl,--image-base=0", "-Wl,--build-id=none", "-Wl,--section-start=.text=0x0",
                               "-Wl,-e,0", obj, "-o", elf])
        subprocess.check_call([zig, "objcopy", "-O", "binary", "--only-section=.text", elf, binf])
        data = open(binf, "rb").read()
    if len(data) != 4 * word:
        sys.exit("unexpected .text size %d (expected %d)" % (len(data), 4 * word))
    words = [int.from_bytes(data[4 * k:4 * k + 4], "little") for k in range(word)]
    out = ["// Generated by src/backend/a64/tools/gen_encoder_cases.py from clang's AArch64 assembler. Do not edit.",
           "// { assembly, emitter call, expected words, word count }"]
    for (i, off, n) in layout:
        asm, cpp, _ = cases[i]
        ws = ", ".join("0x%08Xu" % w for w in words[off:off + n])
        out.append('{"%s", [](Emitter& e) { %s }, {%s}, %d},' % (asm, cpp, ws, n))
    with open(OUT, "w") as fh:
        fh.write("\n".join(out) + "\n")
    print("wrote %d cases to %s" % (len(layout), OUT))


if __name__ == "__main__":
    main()
