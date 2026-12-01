// SPDX-License-Identifier: GPL-2.0-or-later
//
// PoyoPC oracle case generator. See case_gen.h.
//
// Determinism: only integer arithmetic (own PRNG, own bit-level construction of doubles), so a
// (family, count, seed) triple names the same cases on every host and compiler.

#include "case_gen.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace oracle::gen {
namespace {

// ---- PRNG (splitmix64 seeding + xoshiro256**) ----------------------------------------------------

struct Rng {
    uint64_t s[4];
    explicit Rng(uint64_t seed) {
        for (auto& x : s) {
            seed += 0x9E3779B97F4A7C15ull;
            uint64_t z = seed;
            z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
            z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
            x = z ^ (z >> 31);
        }
    }
    static uint64_t Rotl(uint64_t x, int k) { return (x << k) | (x >> (64 - k)); }
    uint64_t Next() {
        const uint64_t r = Rotl(s[1] * 5, 7) * 9;
        const uint64_t t = s[1] << 17;
        s[2] ^= s[0];
        s[3] ^= s[1];
        s[1] ^= s[2];
        s[0] ^= s[3];
        s[2] ^= t;
        s[3] = Rotl(s[3], 45);
        return r;
    }
    uint32_t U32() { return static_cast<uint32_t>(Next() >> 32); }
    uint32_t Below(uint32_t n) { return n == 0 ? 0 : static_cast<uint32_t>((Next() >> 32) % n); }
    int Range(int lo, int hi) { return lo + static_cast<int>(Below(static_cast<uint32_t>(hi - lo + 1))); }
    bool Chance(uint32_t pct) { return Below(100) < pct; }
    template <typename T>
    const T& Pick(const std::vector<T>& v) {
        return v[Below(static_cast<uint32_t>(v.size()))];
    }
};

// ---- Value tables ---------------------------------------------------------------------------------

const std::vector<uint64_t> kSpecialDoubles = {
    0x0000000000000000ull,  // +0
    0x8000000000000000ull,  // -0
    0x0000000000000001ull,  // min double denormal
    0x800FFFFFFFFFFFFFull,  // -max double denormal
    0x0010000000000000ull,  // min double normal
    0x3FF0000000000000ull,  // 1
    0xBFF0000000000000ull,  // -1
    0x3FF8000000000000ull,  // 1.5
    0x4000000000000000ull,  // 2
    0x3FE0000000000000ull,  // 0.5
    0xBFE0000000000000ull,  // -0.5
    0x4004000000000000ull,  // 2.5
    0x400921FB54442D18ull,  // pi
    0x7FEFFFFFFFFFFFFFull,  // max double
    0x7FF0000000000000ull,  // +inf
    0xFFF0000000000000ull,  // -inf
    0x7FF8000000000000ull,  // QNaN
    0xFFF8000000000000ull,  // -QNaN (x86 default NaN)
    0x7FF8000000000123ull,  // QNaN, low payload (lost by single conversion)
    0x7FF0000000000001ull,  // SNaN, low payload
    0xFFF4000000000000ull,  // -SNaN, high payload
    0x7FF00000F0000000ull,  // SNaN, payload in the single-visible bits
    0x47EFFFFFE0000000ull,  // FLT_MAX
    0x47EFFFFFF0000000ull,  // FLT_MAX + half ulp (tie)
    0x47EFFFFFEFFFFFFFull,  // just below that tie
    0x3810000000000000ull,  // FLT_MIN 2^-126
    0x380FFFFFC0000000ull,  // max single denormal
    0x36A0000000000000ull,  // 2^-149 min single denormal
    0x3690000000000000ull,  // 2^-150 (tie between 0 and min denormal)
    0x3FF0000010000000ull,  // 1 + half single ulp (tie, rounds to even = down)
    0x3FF0000030000000ull,  // 1 + 1.5 single ulp (tie, rounds up)
    0x41DFFFFFFFC00000ull,  // 2^31 - 1
    0x41E0000000000000ull,  // 2^31
    0xC1E0000000000000ull,  // -2^31
    0xC1E0000000200000ull,  // -2^31 - 1
};

const std::vector<uint32_t> kSpecialInts = {
    0x00000000, 0x00000001, 0x00000002, 0xFFFFFFFF, 0xFFFFFFFE, 0x7FFFFFFF, 0x80000000,
    0x80000001, 0x0000FFFF, 0x00008000, 0x00007FFF, 0xFFFF8000, 0x0000001F, 0x00000020,
    0x0000003F, 0x12345678, 0xDEADBEEF, 0x00010000,
};

// Single-representable values built at bit level (no host FP).
uint64_t SingleNormalAsDouble(uint32_t sign, int exp, uint32_t mant23) {
    return (static_cast<uint64_t>(sign) << 63) | (static_cast<uint64_t>(exp + 1023) << 52) |
           (static_cast<uint64_t>(mant23 & 0x7FFFFF) << 29);
}
uint64_t SingleDenormAsDouble(uint32_t sign, uint32_t m) {  // m in [1, 2^23): value m * 2^-149
    m &= 0x7FFFFF;
    if (m == 0) m = 1;
    int p = 31;
    while (!(m & (1u << p))) --p;
    const uint64_t mant = (static_cast<uint64_t>(m) - (1ull << p)) << (52 - p);
    return (static_cast<uint64_t>(sign) << 63) | (static_cast<uint64_t>(p - 149 + 1023) << 52) | mant;
}
uint64_t PowerOfTwo(int e, uint32_t sign = 0) {
    return (static_cast<uint64_t>(sign) << 63) | (static_cast<uint64_t>(e + 1023) << 52);
}

// Single bit patterns for memory (lfs, psq_l type 0).
const std::vector<uint32_t> kSpecialFloats = {
    0x00000000, 0x80000000, 0x00000001, 0x807FFFFF, 0x00800000, 0x3F800000, 0xBF800000, 0x3FC00000,
    0x7F7FFFFF, 0x7F800000, 0xFF800000, 0x7FC00000, 0xFFC00000, 0x7FC00123, 0x7F800001, 0xFFA00000,
    0x40490FDB, 0x4B000000, 0x4F000000, 0xCF000000,
};

uint64_t RandomDouble(Rng& r, bool singleish = false) {
    const uint32_t k = r.Below(singleish ? 10 : 12);
    switch (k) {
    case 0:
    case 1: return r.Pick(kSpecialDoubles);
    case 2:
    case 3: {  // single-representable normal around 1
        const uint32_t sg = r.Below(2);
        const int e = r.Range(-12, 12);
        return SingleNormalAsDouble(sg, e, r.U32());
    }
    case 4: {
        const uint32_t sg = r.Below(2);
        const int e = r.Range(-126, 127);
        return SingleNormalAsDouble(sg, e, r.U32());
    }
    case 5: {
        const uint32_t sg = r.Below(2);
        return SingleDenormAsDouble(sg, r.U32());
    }
    case 6: {  // single tie / near tie (low double bits = half single ulp +- small)
        const uint32_t sg = r.Below(2);
        const int e = r.Range(-20, 20);
        uint64_t v = SingleNormalAsDouble(sg, e, r.U32());
        uint64_t low = 1ull << 28;
        const uint32_t t = r.Below(3);
        if (t == 1) low -= 1 + r.Below(4);
        if (t == 2) low += 1 + r.Below(4);
        return v | low;
    }
    case 7: {  // small integers (fctiw, compares)
        const int64_t i = static_cast<int64_t>(r.Below(2001)) - 1000;
        if (i == 0) return 0;
        uint64_t a = static_cast<uint64_t>(i < 0 ? -i : i);
        int p = 63;
        while (!(a & (1ull << p))) --p;
        const uint64_t mant = (a - (1ull << p)) << (52 - p);
        return (static_cast<uint64_t>(i < 0) << 63) | (static_cast<uint64_t>(p + 1023) << 52) | mant;
    }
    case 8: {  // x.5 values (fctiw ties)
        const uint32_t n = r.Below(64);
        uint64_t a2 = 2ull * n + 1;  // (2n + 1) / 2
        int p = 63;
        while (!(a2 & (1ull << p))) --p;
        const uint64_t mant = (a2 - (1ull << p)) << (52 - p);
        return (static_cast<uint64_t>(r.Below(2)) << 63) | (static_cast<uint64_t>(p - 1 + 1023) << 52) | mant;
    }
    case 9: {
        const uint32_t sg = r.Below(2);
        const int e = r.Range(100, 127);
        return SingleNormalAsDouble(sg, e, r.U32());
    }
    case 10: {  // double normal, wide
        const uint64_t sg = r.Below(2);
        const uint64_t e = static_cast<uint64_t>(r.Range(1023 - 200, 1023 + 200));
        return (sg << 63) | (e << 52) | (r.Next() & 0xFFFFFFFFFFFFFull);
    }
    default: return r.Next();  // anything (NaN payloads, double denormals, huge)
    }
}

uint32_t RandomInt(Rng& r) {
    switch (r.Below(5)) {
    case 0:
    case 1: return r.Pick(kSpecialInts);
    case 2: return r.Below(64);
    case 3: return static_cast<uint32_t>(-static_cast<int32_t>(r.Below(64)));
    default: return r.U32();
    }
}

uint32_t RandomGqr(Rng& r) {
    static const uint32_t types[] = {0, 4, 5, 6, 7};
    const uint32_t st = types[r.Below(5)], ld = types[r.Below(5)];
    const uint32_t sts = r.Chance(30) ? 0 : r.Below(64), lds = r.Chance(30) ? 0 : r.Below(64);
    return st | (sts << 8) | (ld << 16) | (lds << 24);
}

uint32_t RandomFpscr(Rng& r) {
    uint32_t f = r.Below(4);         // RN
    if (r.Chance(25)) f |= 1u << 2;  // NI
    if (r.Chance(30)) {
        // Sticky exception bits (FX, OX, UX, ZX, XX, VX*), FR / FI / FPRF.
        f |= r.U32() & 0x9FF80700u;
        f |= r.U32() & 0x0007F000u;
        const bool vx = (f & 0x01F80700u) != 0;
        if (vx) f |= 1u << 29;
    }
    return f;
}

// ---- Instruction encoding -------------------------------------------------------------------------

struct Insn {
    uint32_t w;
    std::string t;
};

std::string Fmt(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
std::string Fmt(const char* fmt, ...) {
    char buf[160];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    return buf;
}

std::string Suffix(const char* m, bool oe, bool rc) {
    std::string s = m;
    if (oe) s += "o";
    if (rc) s += ".";
    return s;
}

uint32_t EncD(uint32_t op, uint32_t d, uint32_t a, uint32_t imm) {
    return (op << 26) | ((d & 31) << 21) | ((a & 31) << 16) | (imm & 0xFFFF);
}
uint32_t EncX(uint32_t op, uint32_t d, uint32_t a, uint32_t b, uint32_t xo, bool rc) {
    return (op << 26) | ((d & 31) << 21) | ((a & 31) << 16) | ((b & 31) << 11) | ((xo & 0x3FF) << 1) | (rc ? 1u : 0u);
}
uint32_t EncXO(uint32_t d, uint32_t a, uint32_t b, uint32_t xo, bool oe, bool rc) {
    return (31u << 26) | ((d & 31) << 21) | ((a & 31) << 16) | ((b & 31) << 11) | (oe ? 1u << 10 : 0u) |
           ((xo & 0x1FF) << 1) | (rc ? 1u : 0u);
}
uint32_t EncA(uint32_t op, uint32_t d, uint32_t a, uint32_t b, uint32_t c, uint32_t xo, bool rc) {
    return (op << 26) | ((d & 31) << 21) | ((a & 31) << 16) | ((b & 31) << 11) | ((c & 31) << 6) | ((xo & 31) << 1) |
           (rc ? 1u : 0u);
}
uint32_t SprField(uint32_t spr) { return ((spr & 31) << 5) | ((spr >> 5) & 31); }

// Integer XO ops.
struct XoOp {
    const char* m;
    uint32_t xo;
    bool hasB;
    bool hasOe;
};
const std::vector<XoOp> kXoOps = {
    {"add", 266, true, true},    {"addc", 10, true, true},    {"adde", 138, true, true},  {"addme", 234, false, true},
    {"addze", 202, false, true}, {"subf", 40, true, true},    {"subfc", 8, true, true},   {"subfe", 136, true, true},
    {"subfme", 232, false, true}, {"subfze", 200, false, true}, {"neg", 104, false, true}, {"mullw", 235, true, true},
    {"mulhw", 75, true, false},  {"mulhwu", 11, true, false}, {"divw", 491, true, true},  {"divwu", 459, true, true},
};
struct LogOp {
    const char* m;
    uint32_t xo;
    bool hasB;
};
const std::vector<LogOp> kLogOps = {
    {"and", 28, true},    {"andc", 60, true},    {"or", 444, true},     {"orc", 412, true},
    {"xor", 316, true},   {"nand", 476, true},   {"nor", 124, true},    {"eqv", 284, true},
    {"extsb", 954, false}, {"extsh", 922, false}, {"cntlzw", 26, false},
};

Insn Xo(const XoOp& op, int d, int a, int b, bool oe, bool rc) {
    oe = oe && op.hasOe;
    if (op.hasB) return {EncXO(d, a, b, op.xo, oe, rc), Fmt("%s r%d,r%d,r%d", Suffix(op.m, oe, rc).c_str(), d, a, b)};
    return {EncXO(d, a, 0, op.xo, oe, rc), Fmt("%s r%d,r%d", Suffix(op.m, oe, rc).c_str(), d, a)};
}
Insn Log(const LogOp& op, int a, int s, int b, bool rc) {
    if (op.hasB) return {EncX(31, s, a, b, op.xo, rc), Fmt("%s r%d,r%d,r%d", Suffix(op.m, false, rc).c_str(), a, s, b)};
    return {EncX(31, s, a, 0, op.xo, rc), Fmt("%s r%d,r%d", Suffix(op.m, false, rc).c_str(), a, s)};
}
Insn Addi(int d, int a, int16_t imm) { return {EncD(14, d, a, static_cast<uint16_t>(imm)), Fmt("addi r%d,r%d,%d", d, a, imm)}; }
Insn Li(int d, int16_t imm) { return {EncD(14, d, 0, static_cast<uint16_t>(imm)), Fmt("li r%d,%d", d, imm)}; }

Insn BranchRel(int32_t off, bool lk) {
    return {(18u << 26) | (static_cast<uint32_t>(off) & 0x03FFFFFC) | (lk ? 1u : 0u), Fmt("b%s %+d", lk ? "l" : "", off)};
}
Insn Bc(uint32_t bo, uint32_t bi, int32_t off, bool lk) {
    return {(16u << 26) | ((bo & 31) << 21) | ((bi & 31) << 16) | (static_cast<uint32_t>(off) & 0xFFFC) | (lk ? 1u : 0u),
            Fmt("bc%s %u,%u,%+d", lk ? "l" : "", bo, bi, off)};
}
Insn Bclr(uint32_t bo, uint32_t bi, bool lk) {
    return {EncX(19, bo, bi, 0, 16, lk), Fmt("bclr%s %u,%u", lk ? "l" : "", bo, bi)};
}
Insn Bcctr(uint32_t bo, uint32_t bi, bool lk) {
    return {EncX(19, bo, bi, 0, 528, lk), Fmt("bcctr%s %u,%u", lk ? "l" : "", bo, bi)};
}
Insn Mtspr(uint32_t spr, int s, const char* name) {
    return {(31u << 26) | ((s & 31) << 21) | (SprField(spr) << 11) | (467u << 1), Fmt("mtspr %s,r%d", name, s)};
}
Insn Mfspr(int d, uint32_t spr, const char* name) {
    return {(31u << 26) | ((d & 31) << 21) | (SprField(spr) << 11) | (339u << 1), Fmt("mfspr r%d,%s", d, name)};
}

// FP A-form ops (op 63 double, op 59 single, op 4 paired).
struct FOp {
    const char* m;
    uint32_t op;
    uint32_t xo;
    int kind;  // 0: d,a,b   1: d,a,c   2: d,a,c,b   3: d,b   4: d,a,c,b (fsel / ps_sel)
};
const std::vector<FOp> kDoubleOps = {
    {"fadd", 63, 21, 0},   {"fsub", 63, 20, 0},   {"fmul", 63, 25, 1},    {"fdiv", 63, 18, 0},
    {"fmadd", 63, 29, 2},  {"fmsub", 63, 28, 2},  {"fnmadd", 63, 31, 2},  {"fnmsub", 63, 30, 2},
};
const std::vector<FOp> kSingleOps = {
    {"fadds", 59, 21, 0},  {"fsubs", 59, 20, 0},  {"fmuls", 59, 25, 1},   {"fdivs", 59, 18, 0},
    {"fmadds", 59, 29, 2}, {"fmsubs", 59, 28, 2}, {"fnmadds", 59, 31, 2}, {"fnmsubs", 59, 30, 2},
};
const std::vector<FOp> kPairedOps = {
    {"ps_add", 4, 21, 0},    {"ps_sub", 4, 20, 0},    {"ps_mul", 4, 25, 1},    {"ps_div", 4, 18, 0},
    {"ps_madd", 4, 29, 2},   {"ps_msub", 4, 28, 2},   {"ps_nmadd", 4, 31, 2},  {"ps_nmsub", 4, 30, 2},
    {"ps_sum0", 4, 10, 2},   {"ps_sum1", 4, 11, 2},   {"ps_muls0", 4, 12, 1},  {"ps_muls1", 4, 13, 1},
    {"ps_madds0", 4, 14, 2}, {"ps_madds1", 4, 15, 2},
};
const std::vector<FOp> kEstimateOps = {
    {"fres", 59, 24, 3}, {"frsqrte", 63, 26, 3}, {"ps_res", 4, 24, 3}, {"ps_rsqrte", 4, 26, 3},
};
// X-form unary FP ops (op, xo): d,b.
struct FUn {
    const char* m;
    uint32_t op;
    uint32_t xo;
};
const std::vector<FUn> kUnaryOps = {
    {"fneg", 63, 40},   {"fabs", 63, 264},  {"fnabs", 63, 136},   {"fmr", 63, 72},     {"frsp", 63, 12},
    {"fctiw", 63, 14},  {"fctiwz", 63, 15}, {"ps_neg", 4, 40},    {"ps_abs", 4, 264},  {"ps_nabs", 4, 136},
    {"ps_mr", 4, 72},
};
const std::vector<FUn> kMergeOps = {
    {"ps_merge00", 4, 528}, {"ps_merge01", 4, 560}, {"ps_merge10", 4, 592}, {"ps_merge11", 4, 624},
};

Insn FA(const FOp& op, int d, int a, int b, int c, bool rc) {
    const std::string m = Suffix(op.m, false, rc);
    switch (op.kind) {
    case 0: return {EncA(op.op, d, a, b, 0, op.xo, rc), Fmt("%s f%d,f%d,f%d", m.c_str(), d, a, b)};
    case 1: return {EncA(op.op, d, a, 0, c, op.xo, rc), Fmt("%s f%d,f%d,f%d", m.c_str(), d, a, c)};
    case 2:
    case 4: return {EncA(op.op, d, a, b, c, op.xo, rc), Fmt("%s f%d,f%d,f%d,f%d", m.c_str(), d, a, c, b)};
    default: return {EncA(op.op, d, 0, b, 0, op.xo, rc), Fmt("%s f%d,f%d", m.c_str(), d, b)};
    }
}
Insn FUnary(const FUn& op, int d, int b, bool rc) {
    return {EncX(op.op, d, 0, b, op.xo, rc), Fmt("%s f%d,f%d", Suffix(op.m, false, rc).c_str(), d, b)};
}
Insn FMerge(const FUn& op, int d, int a, int b, bool rc) {
    return {EncX(op.op, d, a, b, op.xo, rc), Fmt("%s f%d,f%d,f%d", Suffix(op.m, false, rc).c_str(), d, a, b)};
}

// ---- Case assembly --------------------------------------------------------------------------------

struct Builder {
    Rng& r;
    const GenOptions& o;
    Family fam;
    uint32_t nextId;
    std::vector<Case> out;

    Case New() {
        Case c;
        c.id = nextId++;
        c.start = o.start;
        RegState& s = c.init;
        for (auto& g : s.gpr) g = RandomInt(r);
        s.cr = r.U32();
        s.lr = r.U32() & ~3u;
        s.ctr = r.U32();
        s.xer = r.U32() & 0xE0000000u;
        s.xer |= r.Below(128);
        s.fpscr = RandomFpscr(r);
        s.msr = kDefaultMsr;
        for (auto& q : s.gqr) q = RandomGqr(r);
        for (auto& f : s.fpr) {
            f[0] = RandomDouble(r);
            f[1] = RandomDouble(r, true);
        }
        return c;
    }

    void Finish(Case& c, const std::vector<Insn>& code) {
        std::string name = FamilyName(fam);
        name += ":";
        for (size_t i = 0; i < code.size(); ++i) {
            name += i ? " ; " : " ";
            name += code[i].t;
        }
        c.name = std::move(name);
        c.code.clear();
        for (const Insn& i : code) c.code.push_back(i.w);
        out.push_back(std::move(c));
    }
};

int Gpr(Rng& r) {  // r0 and r3..r10 (r0 reads as 0 in addi / loads)
    const int k = r.Below(9);
    return k == 0 ? 0 : k + 2;
}
int GprD(Rng& r) { return r.Range(3, 10); }
int Fpr(Rng& r) { return r.Range(0, 7); }
// Four FPR numbers and a record bit, drawn in a fixed order (argument evaluation order is unspecified).
struct F4 {
    int d, a, b, c;
    bool rc;
    explicit F4(Rng& r) {
        d = Fpr(r);
        a = Fpr(r);
        b = Fpr(r);
        c = Fpr(r);
        rc = r.Chance(20);
    }
};

uint32_t InsnCount(Rng& r) { return r.Chance(50) ? 1 : 2 + r.Below(5); }

// ---- Families ------------------------------------------------------------------------------------

Insn RandomIntArith(Rng& r) {
    const uint32_t k = r.Below(10);
    if (k < 5) {
        const XoOp& op = r.Pick(kXoOps);
        const int d = GprD(r), a = Gpr(r), b = Gpr(r);
        const bool oe = r.Chance(40), rc = r.Chance(40);
        return Xo(op, d, a, b, oe, rc);
    }
    if (k < 7) {
        const LogOp& op = r.Pick(kLogOps);
        const int d = GprD(r), a = Gpr(r), b = Gpr(r);
        const bool rc = r.Chance(40);
        return Log(op, d, a, b, rc);
    }
    const int d = GprD(r), a = Gpr(r);
    const uint16_t imm = static_cast<uint16_t>(r.Chance(50) ? RandomInt(r) : r.U32());
    switch (r.Below(12)) {
    case 0: return {EncD(14, d, a, imm), Fmt("addi r%d,r%d,%d", d, a, static_cast<int16_t>(imm))};
    case 1: return {EncD(15, d, a, imm), Fmt("addis r%d,r%d,%d", d, a, static_cast<int16_t>(imm))};
    case 2: return {EncD(12, d, a, imm), Fmt("addic r%d,r%d,%d", d, a, static_cast<int16_t>(imm))};
    case 3: return {EncD(13, d, a, imm), Fmt("addic. r%d,r%d,%d", d, a, static_cast<int16_t>(imm))};
    case 4: return {EncD(8, d, a, imm), Fmt("subfic r%d,r%d,%d", d, a, static_cast<int16_t>(imm))};
    case 5: return {EncD(7, d, a, imm), Fmt("mulli r%d,r%d,%d", d, a, static_cast<int16_t>(imm))};
    case 6: return {EncD(28, a, d, imm), Fmt("andi. r%d,r%d,0x%x", d, a, imm)};
    case 7: return {EncD(29, a, d, imm), Fmt("andis. r%d,r%d,0x%x", d, a, imm)};
    case 8: return {EncD(24, a, d, imm), Fmt("ori r%d,r%d,0x%x", d, a, imm)};
    case 9: return {EncD(25, a, d, imm), Fmt("oris r%d,r%d,0x%x", d, a, imm)};
    case 10: return {EncD(26, a, d, imm), Fmt("xori r%d,r%d,0x%x", d, a, imm)};
    default: return {EncD(27, a, d, imm), Fmt("xoris r%d,r%d,0x%x", d, a, imm)};
    }
}

Insn RandomRotate(Rng& r) {
    const int a = GprD(r), s = Gpr(r), b = Gpr(r);
    const bool rc = r.Chance(40);
    const uint32_t sh = r.Below(32), mb = r.Below(32), me = r.Below(32);
    switch (r.Below(7)) {
    case 0:
        return {(21u << 26) | (s << 21) | (a << 16) | (sh << 11) | (mb << 6) | (me << 1) | rc,
                Fmt("%s r%d,r%d,%u,%u,%u", rc ? "rlwinm." : "rlwinm", a, s, sh, mb, me)};
    case 1:
        return {(23u << 26) | (s << 21) | (a << 16) | (b << 11) | (mb << 6) | (me << 1) | rc,
                Fmt("%s r%d,r%d,r%d,%u,%u", rc ? "rlwnm." : "rlwnm", a, s, b, mb, me)};
    case 2:
        return {(20u << 26) | (s << 21) | (a << 16) | (sh << 11) | (mb << 6) | (me << 1) | rc,
                Fmt("%s r%d,r%d,%u,%u,%u", rc ? "rlwimi." : "rlwimi", a, s, sh, mb, me)};
    case 3: return {EncX(31, s, a, b, 24, rc), Fmt("%s r%d,r%d,r%d", rc ? "slw." : "slw", a, s, b)};
    case 4: return {EncX(31, s, a, b, 536, rc), Fmt("%s r%d,r%d,r%d", rc ? "srw." : "srw", a, s, b)};
    case 5: return {EncX(31, s, a, b, 792, rc), Fmt("%s r%d,r%d,r%d", rc ? "sraw." : "sraw", a, s, b)};
    default: return {EncX(31, s, a, sh, 824, rc), Fmt("%s r%d,r%d,%u", rc ? "srawi." : "srawi", a, s, sh)};
    }
}

Insn RandomCompareCr(Rng& r) {
    const uint32_t crf = r.Below(8);
    const int a = Gpr(r), b = Gpr(r), d = GprD(r);
    switch (r.Below(12)) {
    case 0: return {(31u << 26) | (crf << 23) | (a << 16) | (b << 11), Fmt("cmpw cr%u,r%d,r%d", crf, a, b)};
    case 1: return {(31u << 26) | (crf << 23) | (a << 16) | (b << 11) | (32u << 1), Fmt("cmplw cr%u,r%d,r%d", crf, a, b)};
    case 2: {
        const uint16_t imm = static_cast<uint16_t>(RandomInt(r));
        return {(11u << 26) | (crf << 23) | (a << 16) | imm, Fmt("cmpwi cr%u,r%d,%d", crf, a, static_cast<int16_t>(imm))};
    }
    case 3: {
        const uint16_t imm = static_cast<uint16_t>(RandomInt(r));
        return {(10u << 26) | (crf << 23) | (a << 16) | imm, Fmt("cmplwi cr%u,r%d,%u", crf, a, imm)};
    }
    case 4:
    case 5: {
        static const struct {
            const char* m;
            uint32_t xo;
        } ops[] = {{"crand", 257}, {"crandc", 129}, {"creqv", 289}, {"crnand", 225},
                   {"crnor", 33},  {"cror", 449},   {"crorc", 417}, {"crxor", 193}};
        const auto& op = ops[r.Below(8)];
        const uint32_t bd = r.Below(32), ba = r.Below(32), bb = r.Below(32);
        return {EncX(19, bd, ba, bb, op.xo, false), Fmt("%s %u,%u,%u", op.m, bd, ba, bb)};
    }
    case 6: {
        const uint32_t s = r.Below(8);
        return {(19u << 26) | (crf << 23) | (s << 18), Fmt("mcrf cr%u,cr%u", crf, s)};
    }
    case 7: return {(31u << 26) | (crf << 23) | (512u << 1), Fmt("mcrxr cr%u", crf)};
    case 8: return {(31u << 26) | (d << 21) | (19u << 1), Fmt("mfcr r%d", d)};
    case 9: {
        const uint32_t crm = r.Below(256);
        return {(31u << 26) | (b << 21) | (crm << 12) | (144u << 1), Fmt("mtcrf 0x%02x,r%d", crm, b)};
    }
    case 10: return Mtspr(1, b, "xer");
    default: return Mfspr(d, 1, "xer");
    }
}

// Branch family: whole small programs.
void GenBranchCase(Builder& B) {
    Rng& r = B.r;
    Case c = B.New();
    std::vector<Insn> code;
    const uint32_t bo = r.Chance(80) ? r.Pick(std::vector<uint32_t>{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
                                                                    16, 17, 18, 19, 20, 24, 25, 26, 27, 28})
                                     : r.Below(32);
    const uint32_t bi = r.Below(32);
    const bool lk = r.Chance(30);
    switch (r.Below(7)) {
    case 0: {  // conditional skip forward
        if (r.Chance(50)) code.push_back(RandomCompareCr(r));
        code.push_back(Bc(bo, bi, 8, lk));
        code.push_back(Addi(3, 3, 1));
        code.push_back(Addi(4, 4, 1));
        if (r.Chance(30)) c.init.ctr = r.Below(3);  // CTR near zero
        break;
    }
    case 1: {  // loop with a decrementing bc (CTR small so it ends)
        const uint32_t dbo = r.Pick(std::vector<uint32_t>{16, 17, 0, 8, 24, 25});
        c.init.ctr = 1 + r.Below(6);
        code.push_back(Li(3, 0));
        code.push_back(Addi(3, 3, 1));
        code.push_back(Bc(dbo, bi, -4, false));
        code.push_back(Addi(4, 3, 0));
        break;
    }
    case 2: {  // bclr to a target inside the window
        if (r.Chance(50)) code.push_back(RandomCompareCr(r));
        const uint32_t base = static_cast<uint32_t>(code.size());
        code.push_back(Bclr(bo, bi, lk));
        code.push_back(Addi(3, 3, 1));
        code.push_back(Addi(4, 4, 1));
        c.init.lr = c.start + 4 * (base + 2);
        if (r.Chance(30)) c.init.ctr = r.Below(3);
        break;
    }
    case 3: {  // bcctr (BO must not decrement)
        const uint32_t cbo = bo | 4u;
        if (r.Chance(50)) code.push_back(RandomCompareCr(r));
        const uint32_t base = static_cast<uint32_t>(code.size());
        code.push_back(Bcctr(cbo, bi, lk));
        code.push_back(Addi(3, 3, 1));
        code.push_back(Addi(4, 4, 1));
        c.init.ctr = c.start + 4 * (base + 2);
        break;
    }
    case 4: {  // bl / blr subroutine (BLR optimization)
        code.push_back(BranchRel(12, true));  // 0: bl sub
        code.push_back(Addi(3, 3, 1));        // 1
        code.push_back(BranchRel(12, false)); // 2: b end
        code.push_back(Addi(4, 4, 1));        // 3: sub
        code.push_back(Bclr(20, 0, false));   // 4: blr
        break;
    }
    case 5: {  // nested calls with mflr / mtlr
        code.push_back(BranchRel(20, true));   // 0: bl sub1 (5)
        code.push_back(Addi(3, 3, 1));         // 1
        code.push_back(BranchRel(40, false));  // 2: b end (12)
        code.push_back(Addi(5, 5, 1));         // 3: sub2
        code.push_back(Bclr(20, 0, false));    // 4: blr
        code.push_back(Mfspr(6, 8, "lr"));     // 5: sub1: mflr r6
        code.push_back(BranchRel(-12, true));  // 6: bl sub2 (3)
        code.push_back(Mtspr(8, 6, "lr"));     // 7: mtlr r6
        code.push_back(Addi(4, 4, 1));         // 8
        code.push_back(Bclr(20, 0, false));    // 9: blr
        code.push_back(Addi(7, 7, 1));         // 10 (unreached)
        code.push_back(Addi(7, 7, 2));         // 11 (unreached)
        break;
    }
    default: {  // bdnz-family loop with compare inside
        c.init.ctr = 1 + r.Below(5);
        code.push_back(Li(3, 0));
        code.push_back(Addi(3, 3, 3));
        code.push_back({(11u << 26) | (0u << 23) | (3u << 16) | 9u, "cmpwi cr0,r3,9"});
        const uint32_t lbo = r.Pick(std::vector<uint32_t>{0, 2, 8, 10, 16, 18});
        const uint32_t lbi = r.Below(4);
        code.push_back(Bc(lbo, lbi, -8, false));
        code.push_back(Addi(4, 3, 0));
        break;
    }
    }
    c.maxInstructions = 2000;
    B.Finish(c, code);
}

// Memory families share a data window at kDataBase: r4 = base, r5 = small index.
constexpr uint32_t kWin = 0x800;  // initialised / dumped bytes
void SetupDataWindow(Rng& r, Case& c, bool fpData, bool misalign) {
    MemInit m;
    m.address = kDataBase;
    m.bytes.resize(kWin);
    for (uint32_t i = 0; i < kWin; i += 4) {
        uint32_t v = r.U32();
        if (fpData) {
            if ((i & 7) == 0 && r.Chance(50)) {
                const uint64_t d = RandomDouble(r);
                for (int k = 0; k < 8; ++k) m.bytes[i + k] = static_cast<uint8_t>(d >> (56 - 8 * k));
                i += 4;
                continue;
            }
            if (r.Chance(50)) v = r.Pick(kSpecialFloats);
            else if (r.Chance(50)) {
                const uint64_t d = RandomDouble(r, true);  // a single, as float bits (exact)
                const uint32_t exp = static_cast<uint32_t>((d >> 52) & 0x7FF);
                if (exp >= 1023 - 126 && exp <= 1023 + 127)
                    v = (static_cast<uint32_t>(d >> 63) << 31) | ((exp - 1023 + 127) << 23) |
                        static_cast<uint32_t>((d >> 29) & 0x7FFFFF);
            }
        }
        for (int k = 0; k < 4; ++k) m.bytes[i + k] = static_cast<uint8_t>(v >> (24 - 8 * k));
    }
    c.memInit.push_back(std::move(m));
    c.memRead.push_back({kDataBase, kWin});
    const uint32_t mirror = r.Below(10);  // cached / uncached view of the same bytes
    const uint32_t view = mirror == 0 ? 0xC0000000u : 0x80000000u;
    const uint32_t off = r.Below(16) * 4;
    const uint32_t mis = (misalign && r.Chance(20)) ? r.Below(4) : 0;
    c.init.gpr[4] = (kDataBase & 0x3FFFFFFF) + view + 0x400 + off + mis;
    c.init.gpr[5] = static_cast<uint32_t>(r.Range(-0x40, 0x40));
    if (!misalign && !r.Chance(5)) c.init.gpr[5] &= ~3u;
    c.init.xer = (c.init.xer & ~0x7Fu) | r.Below(25);  // lswx / stswx byte count: stay clear of r4 / r5
}

// `mis` is the misalignment of r4: string / multiple / FP accesses compensate it in most cases
// (Dolphin's Interpreter raises an alignment exception for unaligned lmw / stmw / FP accesses,
// Jit64 does not; a few unaligned ones stay in to catalogue that).
Insn RandomLoadStore(Rng& r, uint32_t mis) {
    static const struct {
        const char* m;
        uint32_t op;  // D-form opcode
        bool store;
        bool update;
    } dforms[] = {{"lwz", 32, false, false},  {"lwzu", 33, false, true}, {"lbz", 34, false, false},
                  {"lbzu", 35, false, true},  {"stw", 36, true, false},  {"stwu", 37, true, true},
                  {"stb", 38, true, false},   {"stbu", 39, true, true},  {"lhz", 40, false, false},
                  {"lhzu", 41, false, true},  {"lha", 42, false, false}, {"lhau", 43, false, true},
                  {"sth", 44, true, false},   {"sthu", 45, true, true}};
    static const struct {
        const char* m;
        uint32_t xo;
        bool store;
        bool update;
    } xforms[] = {{"lwzx", 23, false, false},   {"lwzux", 55, false, true},  {"lbzx", 87, false, false},
                  {"lbzux", 119, false, true},  {"stwx", 151, true, false},  {"stwux", 183, true, true},
                  {"stbx", 215, true, false},   {"stbux", 247, true, true},  {"lhzx", 279, false, false},
                  {"lhzux", 311, false, true},  {"lhax", 343, false, false}, {"lhaux", 375, false, true},
                  {"sthx", 407, true, false},   {"sthux", 439, true, true},  {"lwbrx", 534, false, false},
                  {"lhbrx", 790, false, false}, {"stwbrx", 662, true, false}, {"sthbrx", 918, true, false}};
    const int d = r.Chance(80) ? r.Range(6, 12) : r.Pick(std::vector<int>{0, 3});
    const uint32_t k = r.Below(20);
    if (k < 8) {
        const auto& f = dforms[r.Below(14)];
        const int16_t off = static_cast<int16_t>(f.update ? r.Range(-0x40, 0x40) : r.Range(-0x100, 0x100));
        const int a = (f.update || r.Chance(90)) ? 4 : 0;
        if (a == 0) return Li(d, static_cast<int16_t>(r.Below(100)));  // (rA)=0 would address 0: skip
        return {EncD(f.op, d, a, static_cast<uint16_t>(off)), Fmt("%s r%d,%d(r%d)", f.m, d, off, a)};
    }
    if (k < 16) {
        const auto& f = xforms[r.Below(18)];
        return {EncX(31, d, 4, 5, f.xo, false), Fmt("%s r%d,r4,r5", f.m, d)};
    }
    switch (r.Below(6)) {
    case 0: {
        const int rd = r.Range(20, 31);
        int16_t off = static_cast<int16_t>(r.Range(-0x80, 0x80) & ~3);
        if (!r.Chance(5)) off = static_cast<int16_t>(off - static_cast<int16_t>(mis));
        return {EncD(46, rd, 4, static_cast<uint16_t>(off)), Fmt("lmw r%d,%d(r4)", rd, off)};
    }
    case 1: {
        const int rs = r.Range(20, 31);
        int16_t off = static_cast<int16_t>(r.Range(-0x80, 0x80) & ~3);
        if (!r.Chance(5)) off = static_cast<int16_t>(off - static_cast<int16_t>(mis));
        return {EncD(47, rs, 4, static_cast<uint16_t>(off)), Fmt("stmw r%d,%d(r4)", rs, off)};
    }
    case 2: {
        const int rd = r.Range(20, 24);
        const uint32_t nb = r.Below(32);  // 0 = 32 bytes
        return {EncX(31, rd, 4, nb, 597, false), Fmt("lswi r%d,r4,%u", rd, nb)};
    }
    case 3: {
        const int rs = r.Range(20, 24);
        const uint32_t nb = r.Below(32);
        return {EncX(31, rs, 4, nb, 725, false), Fmt("stswi r%d,r4,%u", rs, nb)};
    }
    case 4: {
        const int rd = r.Range(20, 24);
        return r.Chance(50) ? Insn{EncX(31, rd, 4, 5, 533, false), Fmt("lswx r%d,r4,r5", rd)}
                            : Insn{EncX(31, rd, 4, 5, 661, false), Fmt("stswx r%d,r4,r5", rd)};
    }
    default: return {EncX(31, 0, 4, 5, 1014, false), "dcbz r4,r5"};
    }
}

Insn RandomFpLoadStore(Rng& r, uint32_t mis) {
    static const struct {
        const char* m;
        uint32_t op;
        bool update;
    } dforms[] = {{"lfs", 48, false},  {"lfsu", 49, true},  {"lfd", 50, false},  {"lfdu", 51, true},
                  {"stfs", 52, false}, {"stfsu", 53, true}, {"stfd", 54, false}, {"stfdu", 55, true}};
    static const struct {
        const char* m;
        uint32_t xo;
    } xforms[] = {{"lfsx", 535},  {"lfsux", 567},  {"lfdx", 599},  {"lfdux", 631}, {"stfsx", 663},
                  {"stfsux", 695}, {"stfdx", 727}, {"stfdux", 759}, {"stfiwx", 983}};
    const int f = Fpr(r);
    if (r.Chance(60)) {
        const auto& op = dforms[r.Below(8)];
        int16_t off = static_cast<int16_t>(op.update ? r.Range(-0x40, 0x40) : r.Range(-0x100, 0x100));
        if (!r.Chance(5)) off = static_cast<int16_t>((off & ~3) - static_cast<int16_t>(mis));
        return {EncD(op.op, f, 4, static_cast<uint16_t>(off)), Fmt("%s f%d,%d(r4)", op.m, f, off)};
    }
    const auto& op = xforms[r.Below(9)];
    return {EncX(31, f, 4, 5, op.xo, false), Fmt("%s f%d,r4,r5", op.m, f)};
}

Insn RandomFpDouble(Rng& r) {
    const bool rc = r.Chance(25);
    if (r.Chance(75)) {
        const FOp& op = r.Pick(kDoubleOps);
        const F4 f(r);
        return FA(op, f.d, f.a, f.b, f.c, rc);
    }
    const FUn& op = kUnaryOps[r.Below(4)];
    const F4 f(r);
    return FUnary(op, f.d, f.b, rc);
}
Insn RandomFpSingle(Rng& r) {
    const bool rc = r.Chance(25);
    if (r.Chance(85)) {
        const FOp& op = r.Pick(kSingleOps);
        const F4 f(r);
        return FA(op, f.d, f.a, f.b, f.c, rc);
    }
    const F4 f(r);
    return FUnary(kUnaryOps[4], f.d, f.b, rc);  // frsp
}
Insn RandomPaired(Rng& r) {
    const bool rc = r.Chance(15);
    const uint32_t k = r.Below(10);
    if (k < 6) {
        const FOp& op = r.Pick(kPairedOps);
        const F4 f(r);
        return FA(op, f.d, f.a, f.b, f.c, rc);
    }
    if (k < 8) {
        const FUn& op = r.Pick(kMergeOps);
        const F4 f(r);
        return FMerge(op, f.d, f.a, f.b, rc);
    }
    if (k < 9) {
        const FUn& op = kUnaryOps[7 + r.Below(4)];
        const F4 f(r);
        return FUnary(op, f.d, f.b, rc);
    }
    if (r.Chance(50)) {
        const F4 f(r);
        return FA({"ps_sel", 4, 23, 4}, f.d, f.a, f.b, f.c, rc);
    }
    const FOp& op = kEstimateOps[2 + r.Below(2)];
    const F4 f(r);
    return FA(op, f.d, 0, f.b, 0, rc);
}
Insn RandomEstimate(Rng& r) {
    const FOp& op = r.Pick(kEstimateOps);
    const F4 f(r);
    return FA(op, f.d, 0, f.b, 0, r.Chance(20));
}
Insn RandomConvert(Rng& r) {
    const uint32_t k = r.Below(10);
    const F4 f(r);
    const bool rc = r.Chance(20);
    if (k < 4) return FUnary(kUnaryOps[5], f.d, f.b, rc);  // fctiw
    if (k < 8) return FUnary(kUnaryOps[6], f.d, f.b, rc);  // fctiwz
    return FUnary(kUnaryOps[4], f.d, f.b, rc);             // frsp
}
Insn RandomCompareFp(Rng& r) {
    const uint32_t crf = r.Below(8);
    const int a = Fpr(r), b = Fpr(r);
    switch (r.Below(8)) {
    case 0: return {(63u << 26) | (crf << 23) | (a << 16) | (b << 11), Fmt("fcmpu cr%u,f%d,f%d", crf, a, b)};
    case 1: return {(63u << 26) | (crf << 23) | (a << 16) | (b << 11) | (32u << 1), Fmt("fcmpo cr%u,f%d,f%d", crf, a, b)};
    case 2: return {(4u << 26) | (crf << 23) | (a << 16) | (b << 11), Fmt("ps_cmpu0 cr%u,f%d,f%d", crf, a, b)};
    case 3: return {(4u << 26) | (crf << 23) | (a << 16) | (b << 11) | (64u << 1), Fmt("ps_cmpu1 cr%u,f%d,f%d", crf, a, b)};
    case 4: return {(4u << 26) | (crf << 23) | (a << 16) | (b << 11) | (32u << 1), Fmt("ps_cmpo0 cr%u,f%d,f%d", crf, a, b)};
    case 5: return {(4u << 26) | (crf << 23) | (a << 16) | (b << 11) | (96u << 1), Fmt("ps_cmpo1 cr%u,f%d,f%d", crf, a, b)};
    case 6: {
        const F4 f(r);
        return FA({"fsel", 63, 23, 4}, f.d, a, b, f.c, f.rc);
    }
    default: {
        const F4 f(r);
        return FA({"ps_sel", 4, 23, 4}, f.d, a, b, f.c, f.rc);
    }
    }
}
Insn RandomFpscrOp(Rng& r) {
    const bool rc = r.Chance(20);
    switch (r.Below(6)) {
    case 0: {
        const int d = Fpr(r);
        return {EncX(63, d, 0, 0, 583, rc), Fmt("%s f%d", rc ? "mffs." : "mffs", d)};
    }
    case 1: {
        const uint32_t fm = r.Chance(30) ? 0xFF : r.Below(256);
        const int b = Fpr(r);
        return {(63u << 26) | (fm << 17) | (static_cast<uint32_t>(b) << 11) | (711u << 1) | rc,
                Fmt("%s 0x%02x,f%d", rc ? "mtfsf." : "mtfsf", fm, b)};
    }
    case 2: {
        const uint32_t crf = r.Below(8), imm = r.Below(16);
        return {(63u << 26) | (crf << 23) | (imm << 12) | (134u << 1) | rc, Fmt("%s %u,%u", rc ? "mtfsfi." : "mtfsfi", crf, imm)};
    }
    case 3: {
        const uint32_t bt = r.Below(32);
        return {EncX(63, bt, 0, 0, 70, rc), Fmt("%s %u", rc ? "mtfsb0." : "mtfsb0", bt)};
    }
    case 4: {
        const uint32_t bt = r.Below(32);
        return {EncX(63, bt, 0, 0, 38, rc), Fmt("%s %u", rc ? "mtfsb1." : "mtfsb1", bt)};
    }
    default: {
        const uint32_t d = r.Below(8), s = r.Below(8);
        return {(63u << 26) | (d << 23) | (s << 18) | (64u << 1), Fmt("mcrfs cr%u,cr%u", d, s)};
    }
    }
}
Insn RandomQuant(Rng& r) {
    const int f = Fpr(r);
    const uint32_t w = r.Chance(30) ? 1 : 0, i = r.Below(8);
    const uint32_t k = r.Below(8);
    if (k < 4) {
        static const char* names[] = {"psq_l", "psq_lu", "psq_st", "psq_stu"};
        static const uint32_t ops[] = {56, 57, 60, 61};
        const int16_t off = static_cast<int16_t>(r.Range(-0x80, 0x80));
        return {(ops[k] << 26) | (static_cast<uint32_t>(f) << 21) | (4u << 16) | (w << 15) | (i << 12) |
                    (static_cast<uint32_t>(off) & 0xFFF),
                Fmt("%s f%d,%d(r4),%u,qr%u", names[k], f, off, w, i)};
    }
    static const char* names[] = {"psq_lx", "psq_stx", "psq_lux", "psq_stux"};
    static const uint32_t xos[] = {6, 7, 38, 39};
    const uint32_t j = k - 4;
    return {(4u << 26) | (static_cast<uint32_t>(f) << 21) | (4u << 16) | (5u << 11) | (w << 10) | (i << 7) | (xos[j] << 1),
            Fmt("%s f%d,r4,r5,%u,qr%u", names[j], f, w, i)};
}

// Values for quantized stores: within / outside every integer type's range, fractions, NaN, inf.
uint64_t QuantValue(Rng& r) {
    static const std::vector<int> ints = {0, 1, -1, 127, 128, -128, -129, 255, 256, 32767, 32768, -32768, -32769, 65535, 65536};
    switch (r.Below(4)) {
    case 0: {
        const int v = r.Pick(ints);
        if (v == 0) return r.Chance(50) ? 0 : 0x8000000000000000ull;
        uint64_t a = static_cast<uint64_t>(v < 0 ? -v : v);
        int p = 63;
        while (!(a & (1ull << p))) --p;
        uint64_t bits = (static_cast<uint64_t>(v < 0) << 63) | (static_cast<uint64_t>(p + 1023) << 52) |
                        ((a - (1ull << p)) << (52 - p));
        if (r.Chance(40)) bits |= 1ull << (51 - p);  // + 0.5 ulp-ish fraction
        return bits;
    }
    case 1: {
        const uint32_t sg = r.Below(2);
        const int e = r.Range(-10, 17);
        return SingleNormalAsDouble(sg, e, r.U32());
    }
    default: return RandomDouble(r, true);
    }
}

void SingleInsnCases(Builder& B, uint32_t n, Insn (*gen)(Rng&), bool singleishFpr = false) {
    for (uint32_t i = 0; i < n; ++i) {
        Case c = B.New();
        if (singleishFpr)
            for (auto& f : c.init.fpr) f[0] = RandomDouble(B.r, true);
        std::vector<Insn> code;
        const uint32_t cnt = InsnCount(B.r);
        for (uint32_t k = 0; k < cnt; ++k) code.push_back(gen(B.r));
        B.Finish(c, code);
    }
}

// Directed: integer XO / logical ops over pairs of special ints, with CA / SO random.
void GenIntSpecial(Builder& B, uint32_t cap) {
    const auto& v = kSpecialInts;
    for (const XoOp& op : kXoOps) {
        for (size_t i = 0; i < v.size(); ++i) {
            for (size_t j = 0; j < (op.hasB ? v.size() : 1); ++j) {
                if (cap && B.out.size() >= cap) return;
                Case c = B.New();
                c.init.gpr[3] = v[i];
                c.init.gpr[4] = v[j];
                const bool oe = op.hasOe && B.r.Chance(50), rc = B.r.Chance(50);
                B.Finish(c, {Xo(op, 5, 3, 4, oe, rc)});
            }
        }
    }
    for (const LogOp& op : kLogOps) {
        for (size_t i = 0; i < v.size(); ++i) {
            for (size_t j = 0; j < (op.hasB ? v.size() : 1); ++j) {
                if (cap && B.out.size() >= cap) return;
                Case c = B.New();
                c.init.gpr[3] = v[i];
                c.init.gpr[4] = v[j];
                B.Finish(c, {Log(op, 5, 3, 4, B.r.Chance(50))});
            }
        }
    }
}

// Directed: FP arithmetic over pairs of special values.
void GenFpSpecial(Builder& B, uint32_t cap) {
    const auto& v = kSpecialDoubles;
    const size_t n = v.size();
    auto setPair = [&](Case& c, size_t i, size_t j, bool paired) {
        c.init.fpr[1][0] = v[i];
        c.init.fpr[2][0] = v[j];
        c.init.fpr[3][0] = B.r.Pick(v);
        if (paired) {
            c.init.fpr[1][1] = v[(i + 7) % n];
            c.init.fpr[2][1] = v[(j + 11) % n];
            c.init.fpr[3][1] = B.r.Pick(v);
        }
    };
    std::vector<FOp> bin;
    for (const auto* t : {&kDoubleOps, &kSingleOps, &kPairedOps})
        for (const FOp& op : *t) bin.push_back(op);
    for (const FOp& op : bin) {
        const bool paired = op.op == 4;
        for (size_t i = 0; i < n; ++i) {
            for (size_t j = 0; j < n; ++j) {
                if (cap && B.out.size() >= cap) return;
                Case c = B.New();
                setPair(c, i, j, paired);
                // f1 = a, f2 = b or c (multiplicand), f3 = the addend of fused ops
                Insn ins = op.kind == 1 ? FA(op, 5, 1, 0, 2, B.r.Chance(20)) : FA(op, 5, 1, op.kind == 0 ? 2 : 3, 2, B.r.Chance(20));
                B.Finish(c, {ins});
            }
        }
    }
    std::vector<FOp> un = kEstimateOps;
    for (const FOp& op : un) {
        for (size_t i = 0; i < n; ++i) {
            for (uint32_t rn = 0; rn < 4; ++rn) {
                if (cap && B.out.size() >= cap) return;
                Case c = B.New();
                setPair(c, i, (i + 3) % n, op.op == 4);
                c.init.fpscr = (c.init.fpscr & ~3u) | rn;
                B.Finish(c, {FA(op, 5, 0, 1, 0, B.r.Chance(20))});
            }
        }
    }
    for (const FUn& op : kUnaryOps) {
        for (size_t i = 0; i < n; ++i) {
            for (uint32_t rn = 0; rn < 4; ++rn) {
                if (cap && B.out.size() >= cap) return;
                Case c = B.New();
                setPair(c, i, (i + 3) % n, op.op == 4);
                c.init.fpscr = (c.init.fpscr & ~3u) | rn;
                B.Finish(c, {FUnary(op, 5, 1, B.r.Chance(20))});
            }
        }
    }
}

// Directed: single rounding of ties / near ties under every RN and NI, and fused single ops whose
// exact result is a tie that double rounding would break (the error-free tie test).
void GenFpRounding(Builder& B, uint32_t cap) {
    Rng& r = B.r;
    auto mk = [&](uint32_t rn, bool ni) {
        Case c = B.New();
        c.init.fpscr = rn | (ni ? 4u : 0u);
        return c;
    };
    // 1. Tie values through frsp, fadds x+0, fmuls x*1, ps_add, fmadds x*1+0.
    std::vector<uint64_t> ties;
    for (int e : {0, -1, 5, -20, 100, 127, -126, -127, -130, -149, -150})
        for (uint64_t low : {1ull << 28, (1ull << 28) - 1, (1ull << 28) + 1, 3ull << 28}) {
            const uint32_t m = r.U32() & 0x7FFFFE;
            for (uint32_t odd : {0u, 1u}) ties.push_back(SingleNormalAsDouble(r.Below(2), e, m | odd) | low);
        }
    const uint64_t one = PowerOfTwo(0), zero = 0;
    for (uint64_t x : ties) {
        for (uint32_t rn = 0; rn < 4; ++rn) {
            for (bool ni : {false, true}) {
                if (cap && B.out.size() >= cap) return;
                Case c = mk(rn, ni);
                c.init.fpr[1][0] = x;
                c.init.fpr[1][1] = ties[r.Below(static_cast<uint32_t>(ties.size()))];
                c.init.fpr[2][0] = one;
                c.init.fpr[2][1] = one;
                c.init.fpr[3][0] = zero;
                c.init.fpr[3][1] = 0x8000000000000000ull;
                std::vector<Insn> code;
                switch (r.Below(6)) {
                case 0: code.push_back(FUnary(kUnaryOps[4], 5, 1, false)); break;
                case 1: code.push_back(FA(kSingleOps[0], 5, 1, 3, 0, false)); break;
                case 2: code.push_back(FA(kSingleOps[2], 5, 1, 0, 2, false)); break;
                case 3: code.push_back(FA(kPairedOps[0], 5, 1, 3, 0, false)); break;
                case 4: code.push_back(FA(kSingleOps[4], 5, 1, 3, 2, false)); break;
                default: code.push_back(FA(kPairedOps[4], 5, 1, 3, 2, false)); break;
                }
                B.Finish(c, code);
            }
        }
    }
    // 2. Fused single ops: a, c with 13-bit odd significands (1.xxx with 12 fraction bits) whose product
    //    has exactly 25 significant bits, i.e. is an exact single tie, plus a tiny addend (lost when the
    //    product is rounded to double first).
    std::vector<FOp> fused = {kSingleOps[4], kSingleOps[5], kSingleOps[6], kSingleOps[7], kSingleOps[2],
                              kPairedOps[2], kPairedOps[4], kPairedOps[5], kPairedOps[6], kPairedOps[7],
                              kPairedOps[10], kPairedOps[11], kPairedOps[12], kPairedOps[13]};
    for (int iter = 0; iter < 400; ++iter) {
        uint32_t i = 0, j = 0;
        do {
            i = 2 * r.Below(2048) + 1;
            j = 2 * r.Below(2048) + 1;
        } while (static_cast<uint64_t>(4096u + i) * (4096u + j) >= (1ull << 25));
        const int ea = r.Range(-8, 8), ec = r.Range(-8, 8);
        const uint64_t a = (static_cast<uint64_t>(r.Below(2)) << 63) | (static_cast<uint64_t>(ea + 1023) << 52) |
                           (static_cast<uint64_t>(i) << 40);
        const uint64_t cc = (static_cast<uint64_t>(r.Below(2)) << 63) | (static_cast<uint64_t>(ec + 1023) << 52) |
                            (static_cast<uint64_t>(j) << 40);
        const int k = r.Range(25, 90);
        uint64_t b = r.Chance(10) ? (r.Chance(50) ? 0 : 0x8000000000000000ull) : PowerOfTwo(ea + ec - k, r.Below(2));
        const FOp& op = fused[r.Below(static_cast<uint32_t>(fused.size()))];
        for (uint32_t rn = 0; rn < 4; ++rn) {
            if (cap && B.out.size() >= cap) return;
            Case c = mk(rn, r.Chance(20));
            c.init.fpr[1][0] = a;
            c.init.fpr[2][0] = cc;
            c.init.fpr[3][0] = b;
            c.init.fpr[1][1] = cc;
            c.init.fpr[2][1] = a;
            c.init.fpr[3][1] = b ^ 0x8000000000000000ull;
            B.Finish(c, {op.kind == 1 ? FA(op, 5, 1, 0, 2, false) : FA(op, 5, 1, 3, 2, false)});
        }
    }
}

Insn RandomMixed(Rng& r) {
    switch (r.Below(8)) {
    case 0: return RandomIntArith(r);
    case 1: return RandomRotate(r);
    case 2: return RandomCompareCr(r);
    case 3: return RandomFpDouble(r);
    case 4: return RandomFpSingle(r);
    case 5:
    case 6: return RandomPaired(r);
    default: return RandomCompareFp(r);
    }
}

}  // namespace

const std::vector<uint64_t>& SpecialDoubles() { return kSpecialDoubles; }
const std::vector<uint32_t>& SpecialInts() { return kSpecialInts; }

const char* FamilyName(Family f) {
    switch (f) {
    case Family::IntArith: return "int_arith";
    case Family::IntSpecial: return "int_special";
    case Family::Rotate: return "rotate";
    case Family::CompareCr: return "compare_cr";
    case Family::Branch: return "branch";
    case Family::LoadStore: return "load_store";
    case Family::FpLoadStore: return "fp_load_store";
    case Family::FpDouble: return "fp_double";
    case Family::FpSingle: return "fp_single";
    case Family::FpSpecial: return "fp_special";
    case Family::FpRounding: return "fp_rounding";
    case Family::FpEstimate: return "fp_estimate";
    case Family::FpConvert: return "fp_convert";
    case Family::FpCompare: return "fp_compare";
    case Family::Fpscr: return "fpscr";
    case Family::Paired: return "paired";
    case Family::Quantized: return "quantized";
    case Family::Mixed: return "mixed";
    case Family::Count: break;
    }
    return "?";
}

bool FamilyFromName(const std::string& name, Family& out) {
    for (uint32_t i = 0; i < static_cast<uint32_t>(Family::Count); ++i) {
        if (name == FamilyName(static_cast<Family>(i))) {
            out = static_cast<Family>(i);
            return true;
        }
    }
    return false;
}

std::vector<Family> AllFamilies() {
    std::vector<Family> v;
    for (uint32_t i = 0; i < static_cast<uint32_t>(Family::Count); ++i) v.push_back(static_cast<Family>(i));
    return v;
}

bool IsDirected(Family f) { return f == Family::IntSpecial || f == Family::FpSpecial || f == Family::FpRounding; }

std::vector<Case> Generate(Family f, const GenOptions& o) {
    Rng r(o.seed * 0x100000001B3ull + static_cast<uint64_t>(f) * 0x9E3779B97F4A7C15ull + 17);
    Builder B{r, o, f, o.firstId, {}};
    const uint32_t n = o.count;
    switch (f) {
    case Family::IntArith: SingleInsnCases(B, n, RandomIntArith); break;
    case Family::IntSpecial: GenIntSpecial(B, n); break;
    case Family::Rotate: SingleInsnCases(B, n, RandomRotate); break;
    case Family::CompareCr: SingleInsnCases(B, n, RandomCompareCr); break;
    case Family::Branch:
        for (uint32_t i = 0; i < n; ++i) GenBranchCase(B);
        break;
    case Family::LoadStore:
    case Family::FpLoadStore:
        for (uint32_t i = 0; i < n; ++i) {
            Case c = B.New();
            SetupDataWindow(r, c, f == Family::FpLoadStore, f == Family::LoadStore);
            const uint32_t mis = c.init.gpr[4] & 3;
            std::vector<Insn> code;
            const uint32_t cnt = InsnCount(r);
            for (uint32_t k = 0; k < cnt; ++k)
                code.push_back(f == Family::LoadStore ? RandomLoadStore(r, mis) : RandomFpLoadStore(r, mis));
            B.Finish(c, code);
        }
        break;
    case Family::FpDouble: SingleInsnCases(B, n, RandomFpDouble); break;
    case Family::FpSingle: SingleInsnCases(B, n, RandomFpSingle); break;
    case Family::FpSpecial: GenFpSpecial(B, n); break;
    case Family::FpRounding: GenFpRounding(B, n); break;
    case Family::FpEstimate: SingleInsnCases(B, n, RandomEstimate); break;
    case Family::FpConvert:
        for (uint32_t i = 0; i < n; ++i) {
            Case c = B.New();
            std::vector<Insn> code;
            const uint32_t cnt = InsnCount(r);
            for (uint32_t k = 0; k < cnt; ++k) code.push_back(RandomConvert(r));
            if (r.Chance(40)) {  // stfiwx the integer result
                SetupDataWindow(r, c, false, false);
                const int fs = Fpr(r);
                code.push_back({EncX(31, fs, 4, 5, 983, false), Fmt("stfiwx f%d,r4,r5", fs)});
            }
            B.Finish(c, code);
        }
        break;
    case Family::FpCompare: SingleInsnCases(B, n, RandomCompareFp); break;
    case Family::Fpscr:
        for (uint32_t i = 0; i < n; ++i) {
            Case c = B.New();
            // FPR low words become FPSCR images for mtfsf: keep enables mostly off.
            for (auto& fr : c.init.fpr)
                if (r.Chance(50)) {
                    const uint32_t lo = r.U32();
                    const uint32_t keep = r.Chance(80) ? ~0xF8u : ~0u;
                    fr[0] = (fr[0] & 0xFFFFFFFF00000000ull) | (lo & keep);
                }
            std::vector<Insn> code;
            const uint32_t cnt = 1 + r.Below(4);
            for (uint32_t k = 0; k < cnt; ++k) code.push_back(r.Chance(70) ? RandomFpscrOp(r) : RandomFpSingle(r));
            B.Finish(c, code);
        }
        break;
    case Family::Paired: SingleInsnCases(B, n, RandomPaired, true); break;
    case Family::Quantized:
        for (uint32_t i = 0; i < n; ++i) {
            Case c = B.New();
            SetupDataWindow(r, c, true, false);
            for (auto& fr : c.init.fpr) {
                fr[0] = QuantValue(r);
                fr[1] = QuantValue(r);
            }
            std::vector<Insn> code;
            const uint32_t cnt = InsnCount(r);
            for (uint32_t k = 0; k < cnt; ++k) code.push_back(RandomQuant(r));
            B.Finish(c, code);
        }
        break;
    case Family::Mixed:
        for (uint32_t i = 0; i < n; ++i) {
            Case c = B.New();
            std::vector<Insn> code;
            const uint32_t cnt = 4 + r.Below(12);
            for (uint32_t k = 0; k < cnt; ++k) code.push_back(RandomMixed(r));
            B.Finish(c, code);
        }
        break;
    case Family::Count: break;
    }
    return std::move(B.out);
}

std::vector<Case> GenerateAll(const GenOptions& o) {
    std::vector<Case> all;
    GenOptions oo = o;
    for (Family f : AllFamilies()) {
        oo.firstId = o.firstId + static_cast<uint32_t>(all.size());
        oo.count = o.count;
        if (IsDirected(f)) oo.count = 0;
        std::vector<Case> v = Generate(f, oo);
        for (Case& c : v) all.push_back(std::move(c));
    }
    return all;
}

}  // namespace oracle::gen
