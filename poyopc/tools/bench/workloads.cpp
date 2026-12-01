// SPDX-License-Identifier: GPL-2.0-or-later
// poyo_bench workloads (see workloads.h).
#include "workloads.h"

#include "bench_common.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>

namespace bench {
namespace {

uint32_t Be32(const std::vector<uint8_t>& d, size_t off) {
    return (uint32_t{d[off]} << 24) | (uint32_t{d[off + 1]} << 16) | (uint32_t{d[off + 2]} << 8) | d[off + 3];
}

bool ReadAll(const std::string& path, std::vector<uint8_t>& out) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    out.clear();
    uint8_t buf[1 << 16];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.insert(out.end(), buf, buf + n);
    std::fclose(f);
    return true;
}

// Deterministic pseudo-random numbers (splitmix64).
struct Rng {
    uint64_t s;
    explicit Rng(uint64_t seed) : s(seed) {}
    uint64_t Next() {
        uint64_t z = (s += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    double Uniform(double lo, double hi) { return lo + (hi - lo) * static_cast<double>(Next() >> 11) / 9007199254740992.0; }
};

// Guest data of one workload: POOL bytes and the OUT bytes compared.
struct Data {
    std::vector<uint8_t> pool;
    uint32_t outRead = 0x1000;
    void Ensure(size_t n) {
        if (pool.size() < n) pool.resize(n, 0);
    }
    void Put32(uint32_t off, uint32_t v) {
        Ensure(off + 4);
        for (int i = 0; i < 4; ++i) pool[off + i] = static_cast<uint8_t>(v >> (24 - 8 * i));
    }
    void PutF64(uint32_t off, double d) {
        uint64_t b;
        std::memcpy(&b, &d, 8);
        Put32(off, static_cast<uint32_t>(b >> 32));
        Put32(off + 4, static_cast<uint32_t>(b));
    }
    void PutF32(uint32_t off, float f) {
        uint32_t b;
        std::memcpy(&b, &f, 4);
        Put32(off, b);
    }
    void PutStr(uint32_t off, const std::string& s) {
        Ensure(off + s.size() + 1);
        std::memcpy(pool.data() + off, s.data(), s.size());
        pool[off + s.size()] = 0;
    }
};

// Registers of the driver (all callee-saved under the EABI, so the callee keeps them).
enum : uint32_t {
    rN = 31,       // iterations left
    rLr = 30,      // LR on entry (the end pc)
    rPool = 29,
    rOut = 28,
    rSum = 27,     // integer checksum
    rIdx8 = 26,    // (rN & 63) * 8
    rChase = 25,   // pointer chasing cursor
};

struct Spec {
    const char* name;
    const char* symbol;   // MAP symbol, or nullptr
    uint32_t address;     // fixed address when symbol is null and the workload calls DOL code (else 0)
    const char* source;   // where a fixed address comes from
    std::function<void(Data&)> data;
    std::function<void(Asm&)> prologue;                 // before the loop (optional)
    std::function<void(Asm&, uint32_t target)> body;    // one iteration (arguments, call, fold)
    std::function<void(Asm&)> helpers;                  // functions after the driver (optional)
};

std::vector<uint8_t> g_lzOriginal;

// Nintendo LZ77 (type 0x10) compressor: greedy, 4 KiB window, matches of 3..18 bytes.
std::vector<uint8_t> CompressLz10(const std::vector<uint8_t>& in) {
    std::vector<uint8_t> out;
    const uint32_t n = static_cast<uint32_t>(in.size());
    out.push_back(0x10);
    out.push_back(static_cast<uint8_t>(n));
    out.push_back(static_cast<uint8_t>(n >> 8));
    out.push_back(static_cast<uint8_t>(n >> 16));
    uint32_t i = 0;
    while (i < n) {
        const size_t flagPos = out.size();
        out.push_back(0);
        for (int bit = 7; bit >= 0 && i < n; --bit) {
            uint32_t bestLen = 0, bestDisp = 0;
            const uint32_t lo = i > 4096 ? i - 4096 : 0;
            for (uint32_t j = i - 1; j + 1 > lo && j < i; --j) {
                uint32_t len = 0;
                while (len < 18 && i + len < n && in[j + len] == in[i + len]) ++len;
                if (len > bestLen) {
                    bestLen = len;
                    bestDisp = i - j;
                    if (len == 18) break;
                }
                if (j == 0) break;
            }
            if (bestLen >= 3) {
                out[flagPos] |= static_cast<uint8_t>(1u << bit);
                out.push_back(static_cast<uint8_t>(((bestLen - 3) << 4) | ((bestDisp - 1) >> 8)));
                out.push_back(static_cast<uint8_t>((bestDisp - 1) & 0xFF));
                i += bestLen;
            } else {
                out.push_back(in[i++]);
            }
        }
    }
    while (out.size() % 4) out.push_back(0);
    return out;
}

// One double per index (64 entries, 8 bytes each) at `off`.
void DoubleTable(Data& d, uint32_t off, uint64_t seed, double lo, double hi) {
    Rng r(seed);
    for (int i = 0; i < 64; ++i) d.PutF64(off + 8 * i, r.Uniform(lo, hi));
}

void StoreRow(Data& d, uint32_t off, const float (&m)[12]) {
    for (int i = 0; i < 12; ++i) d.PutF32(off + 4 * i, m[i]);
}

// A rotation-and-translation 3x4 matrix.
void Mtx(Data& d, uint32_t off, double ax, double ay, double tx, double ty, double tz) {
    const float cx = static_cast<float>(std::cos(ax)), sx = static_cast<float>(std::sin(ax));
    const float cy = static_cast<float>(std::cos(ay)), sy = static_cast<float>(std::sin(ay));
    const float m[12] = {cy, sy * sx, sy * cx, static_cast<float>(tx), 0, cx, -sx, static_cast<float>(ty),
                         -sy, cy * sx, cy * cx, static_cast<float>(tz)};
    StoreRow(d, off, m);
}

std::vector<Spec> MakeSpecs() {
    std::vector<Spec> v;
    const auto none = [](Asm&) {};

    // ---- main.dol: MSL C library -------------------------------------------------------------------------
    v.push_back({"memcpy_4k", "memcpy", 0, "",
                 [](Data& d) {
                     Rng r(1);
                     d.Ensure(4096);
                     for (int i = 0; i < 4096; ++i) d.pool[i] = static_cast<uint8_t>(r.Next());
                 },
                 none,
                 [](Asm& a, uint32_t t) {
                     a.mr(3, rOut);
                     a.mr(4, rPool);
                     a.li(5, 4096);
                     a.blTo(t);
                 },
                 nullptr});
    v.push_back({"memcpy_unaligned_1k", "memcpy", 0, "",
                 [](Data& d) {
                     Rng r(2);
                     d.Ensure(4096);
                     for (int i = 0; i < 4096; ++i) d.pool[i] = static_cast<uint8_t>(r.Next());
                 },
                 none,
                 [](Asm& a, uint32_t t) {
                     a.addi(3, rOut, 1);
                     a.addi(4, rPool, 7);
                     a.li(5, 1021);
                     a.blTo(t);
                 },
                 nullptr});
    v.push_back({"memset_4k", "memset", 0, "", [](Data& d) { d.Ensure(16); }, none,
                 [](Asm& a, uint32_t t) {
                     a.mr(3, rOut);
                     a.rlwinm(4, rN, 0, 24, 31);
                     a.li(5, 4096);
                     a.blTo(t);
                 },
                 nullptr});
    v.push_back({"strlen_255", "strlen", 0, "",
                 [](Data& d) {
                     std::string s;
                     for (int i = 0; i < 255; ++i) s += static_cast<char>('a' + i % 26);
                     d.PutStr(0, s);
                 },
                 none,
                 [](Asm& a, uint32_t t) {
                     a.mr(3, rPool);
                     a.blTo(t);
                     a.add(rSum, rSum, 3);
                 },
                 nullptr});
    v.push_back({"strcmp_255", "strcmp", 0, "",
                 [](Data& d) {
                     std::string s;
                     for (int i = 0; i < 255; ++i) s += static_cast<char>('A' + i % 26);
                     d.PutStr(0, s);
                     s.back() = '#';
                     d.PutStr(0x200, s);
                 },
                 none,
                 [](Asm& a, uint32_t t) {
                     a.mr(3, rPool);
                     a.addi(4, rPool, 0x200);
                     a.blTo(t);
                     a.add(rSum, rSum, 3);
                 },
                 nullptr});
    v.push_back({"strncpy_256", "strncpy", 0, "",
                 [](Data& d) {
                     std::string s;
                     for (int i = 0; i < 200; ++i) s += static_cast<char>('0' + i % 10);
                     d.PutStr(0, s);
                 },
                 none,
                 [](Asm& a, uint32_t t) {
                     a.mr(3, rOut);
                     a.mr(4, rPool);
                     a.li(5, 256);
                     a.blTo(t);
                 },
                 nullptr});
    v.push_back({"strstr_1k", "strstr", 0, "",
                 [](Data& d) {
                     std::string h;
                     Rng r(3);
                     while (h.size() < 1000) h += static_cast<char>('a' + r.Next() % 4);
                     h += "needle!";
                     d.PutStr(0, h);
                     d.PutStr(0x800, "needle!");
                 },
                 none,
                 [](Asm& a, uint32_t t) {
                     a.mr(3, rPool);
                     a.addi(4, rPool, 0x800);
                     a.blTo(t);
                     a.subf(3, rPool, 3);
                     a.add(rSum, rSum, 3);
                 },
                 nullptr});
    v.push_back({"atoi", "atoi", 0, "",
                 [](Data& d) {
                     Rng r(4);
                     for (int i = 0; i < 64; ++i) {
                         char buf[16];
                         std::snprintf(buf, sizeof buf, "%d", static_cast<int>(r.Next() % 2000000000u) - 1000000000);
                         d.PutStr(16 * i, buf);
                     }
                 },
                 none,
                 [](Asm& a, uint32_t t) {
                     a.rlwinm(3, rN, 4, 22, 27);
                     a.add(3, 3, rPool);
                     a.blTo(t);
                     a.add(rSum, rSum, 3);
                 },
                 nullptr});
    v.push_back({"sprintf_int", "sprintf", 0, "",
                 [](Data& d) {
                     d.PutStr(0, "%d,%u,%x|%s|%c|%08X");
                     d.PutStr(0x100, "string-arg");
                 },
                 none,
                 [](Asm& a, uint32_t t) {
                     a.mr(3, rOut);
                     a.mr(4, rPool);
                     a.mr(5, rN);
                     a.LoadImm(6, 0xDEADBEEFu);
                     a.mr(7, rSum);
                     a.addi(8, rPool, 0x100);
                     a.li(9, 'Z');
                     a.mullw(10, rN, rN);
                     a.Word(ppc::kCrClr6);
                     a.blTo(t);
                     a.add(rSum, rSum, 3);
                 },
                 nullptr});
    v.push_back({"sprintf_float", "sprintf", 0, "",
                 [](Data& d) {
                     d.PutStr(0, "%f %.3e %g");
                     DoubleTable(d, 0x100, 5, -1000.0, 1000.0);
                     DoubleTable(d, 0x300, 6, 1e-5, 1e5);
                 },
                 none,
                 [](Asm& a, uint32_t t) {
                     a.addi(9, rPool, 0x100);
                     a.lfdx(1, 9, rIdx8);
                     a.addi(9, rPool, 0x300);
                     a.lfdx(2, 9, rIdx8);
                     a.fmul(3, 1, 2);
                     a.mr(3, rOut);
                     a.mr(4, rPool);
                     a.Word(ppc::kCrSet6);
                     a.blTo(t);
                     a.add(rSum, rSum, 3);
                 },
                 nullptr});

    // ---- main.dol: MSL math (fdlibm, double) ------------------------------------------------------------------
    const auto unaryF64 = [](const char* name, const char* sym, double lo, double hi, uint64_t seed) {
        return Spec{name, sym, 0, "",
                    [=](Data& d) {
                        DoubleTable(d, 0, seed, lo, hi);
                        d.outRead = 512;
                    },
                    [](Asm&) {},
                    [](Asm& a, uint32_t t) {
                        a.lfdx(1, rPool, rIdx8);
                        a.blTo(t);
                        a.stfdx(1, rOut, rIdx8);
                    },
                    nullptr};
    };
    v.push_back(unaryF64("sin", "sin", -10.0, 10.0, 7));
    v.push_back(unaryF64("cos", "cos", -10.0, 10.0, 8));
    v.push_back(unaryF64("sqrt", "sqrt", 1e-3, 1e6, 10));
    v.back().symbol = nullptr;
    v.back().address = 0x80400B48u;
    v.back().source = "wiicompiled game_natives.cpp GameNat_IeeeSqrt";
    v.push_back(unaryF64("tan", "tan", -1.4, 1.4, 9));
    v.back().symbol = nullptr;
    v.back().address = 0x80400AB8u;
    v.back().source = "wiicompiled hle/mtx.cpp (tan, calls __kernel_tan 0x803FFED4)";
    v.push_back({"atan2", "atan2", 0, "",
                 [](Data& d) {
                     DoubleTable(d, 0, 11, -10.0, 10.0);
                     DoubleTable(d, 0x200, 12, -10.0, 10.0);
                     d.outRead = 512;
                 },
                 none,
                 [](Asm& a, uint32_t t) {
                     a.lfdx(1, rPool, rIdx8);
                     a.addi(3, rPool, 0x200);
                     a.lfdx(2, 3, rIdx8);
                     a.blTo(t);
                     a.stfdx(1, rOut, rIdx8);
                 },
                 nullptr});
    v.push_back({"mtSinCosf", "mtSinCosf__FfPfPf", 0, "",
                 [](Data& d) {
                     Rng r(13);
                     for (int i = 0; i < 64; ++i) d.PutF32(4 * i, static_cast<float>(r.Uniform(-7.0, 7.0)));
                     d.outRead = 512;
                 },
                 none,
                 [](Asm& a, uint32_t t) {
                     a.rlwinm(3, rN, 2, 24, 29);
                     a.lfsx(1, rPool, 3);
                     a.add(3, rOut, rIdx8);
                     a.addi(4, 3, 4);
                     a.blTo(t);
                 },
                 nullptr});

    // ---- main.dol: Revolution SDK paired-single matrix library (addresses from wiicompiled hle/mtx.cpp) ----------
    const auto mtxData = [](Data& d) {
        Mtx(d, 0x00, 0.3, 1.1, 1.0, 2.0, 3.0);
        Mtx(d, 0x30, -0.7, 0.4, -5.0, 0.5, 9.0);
        for (int i = 0; i < 16; ++i) Mtx(d, 0x100 + 0x30 * i, 0.1 * i, -0.05 * i, i, -i, 2.0 * i);
        d.outRead = 0x400;
    };
    v.push_back({"PSMTXConcat", nullptr, 0x801EC1B8u, "wiicompiled hle/mtx.cpp", mtxData, none,
                 [](Asm& a, uint32_t t) {
                     a.mr(3, rPool);
                     a.addi(4, rPool, 0x30);
                     a.mr(5, rOut);
                     a.blTo(t);
                 },
                 nullptr});
    v.push_back({"PSMTXInverse", nullptr, 0x801EC41Cu, "wiicompiled hle/mtx.cpp", mtxData, none,
                 [](Asm& a, uint32_t t) {
                     a.addi(3, rPool, 0x30);
                     a.mr(4, rOut);
                     a.blTo(t);
                     a.add(rSum, rSum, 3);
                 },
                 nullptr});
    v.push_back({"PSMTXConcatArray16", nullptr, 0x801EC284u, "wiicompiled hle/mtx.cpp", mtxData, none,
                 [](Asm& a, uint32_t t) {
                     a.mr(3, rPool);
                     a.addi(4, rPool, 0x100);
                     a.mr(5, rOut);
                     a.li(6, 16);
                     a.blTo(t);
                 },
                 nullptr});
    v.push_back({"PSMTXCopy", nullptr, 0x801EC184u, "wiicompiled hle/mtx.cpp", mtxData, none,
                 [](Asm& a, uint32_t t) {
                     a.addi(3, rPool, 0x30);
                     a.mr(4, rOut);
                     a.blTo(t);
                 },
                 nullptr});

    // ---- main.dol: CX LZ77 decompressor -------------------------------------------------------------------------
    v.push_back({"CXUncompressLZ_8k", "CXUncompressLZ", 0, "",
                 [](Data& d) {
                     static const char* const words[] = {"fighter ", "stage ", "item ", "smash ", "final ", "kirby ",
                                                         "link ", "fox ", "falco ", "marth ", "jump ", "shield "};
                     Rng r(14);
                     std::vector<uint8_t> raw;
                     while (raw.size() < 8192) {
                         if (r.Next() % 5 == 0) {
                             raw.push_back(static_cast<uint8_t>('0' + r.Next() % 10));
                         } else {
                             const char* w = words[r.Next() % 12];
                             raw.insert(raw.end(), w, w + std::strlen(w));
                         }
                     }
                     raw.resize(8192);
                     g_lzOriginal = raw;
                     const std::vector<uint8_t> lz = CompressLz10(raw);
                     d.Ensure(lz.size());
                     std::memcpy(d.pool.data(), lz.data(), lz.size());
                     d.outRead = 8192;
                 },
                 none,
                 [](Asm& a, uint32_t t) {
                     a.mr(3, rPool);
                     a.mr(4, rOut);
                     a.blTo(t);
                 },
                 nullptr});

    // ---- main.dol: 64-bit integer division runtime helpers ------------------------------------------------------
    const auto div64 = [](const char* name, const char* sym) {
        return Spec{name, sym, 0, "",
                    [](Data& d) {
                        Rng r(15);
                        for (int i = 0; i < 64; ++i) {
                            const uint64_t n = r.Next();
                            const uint64_t m = (i & 1) ? (r.Next() >> (r.Next() % 60)) | 1 : (r.Next() >> 32) | 1;
                            d.Put32(16 * i, static_cast<uint32_t>(n >> 32));
                            d.Put32(16 * i + 4, static_cast<uint32_t>(n));
                            d.Put32(16 * i + 8, static_cast<uint32_t>(m >> 32));
                            d.Put32(16 * i + 12, static_cast<uint32_t>(m));
                        }
                    },
                    [](Asm&) {},
                    [](Asm& a, uint32_t t) {
                        a.rlwinm(7, rN, 4, 22, 27);
                        a.add(7, 7, rPool);
                        a.lwz(3, 0, 7);
                        a.lwz(4, 4, 7);
                        a.lwz(5, 8, 7);
                        a.lwz(6, 12, 7);
                        a.blTo(t);
                        a.add(rSum, rSum, 4);
                        a.xor_(rSum, rSum, 3);
                    },
                    nullptr};
    };
    v.push_back(div64("div2u", "__div2u"));
    v.push_back(div64("mod2u", "__mod2u"));

    // ---- synthetic kernels (code in the driver window) ---------------------------------------------------------
    v.push_back({"syn_int_alu", nullptr, 0, "",
                 [](Data& d) { d.Ensure(16); },
                 [](Asm& a) {
                     a.LoadImm(3, 0x12345678u);
                     a.LoadImm(4, 0x9ABCDEF1u);
                     a.li(5, 7);
                     a.li(6, 13);
                 },
                 [](Asm& a, uint32_t) {
                     for (int k = 0; k < 4; ++k) {
                         a.add(3, 3, 4);
                         a.xor_(4, 4, 3);
                         a.rlwinm(7, 3, 5, 0, 31);
                         a.mullw(8, 7, 5);
                         a.subf(4, 8, 4);
                         a.slw(9, 4, 6);
                         a.or_(3, 3, 9);
                         a.addi(5, 5, 3);
                         a.and_(10, 3, 4);
                         a.add(rSum, rSum, 10);
                     }
                 },
                 nullptr});
    v.push_back({"syn_fp_double", nullptr, 0, "",
                 [](Data& d) {
                     d.PutF64(0, 0.999999);
                     d.PutF64(8, 1e-7);
                     d.PutF64(16, 1.0);
                     d.outRead = 64;
                 },
                 [](Asm& a) {
                     a.lfd(1, 0, rPool);
                     a.lfd(2, 8, rPool);
                     a.lfd(3, 16, rPool);
                     a.fmr(4, 3);
                     a.fmr(5, 3);
                     a.fmr(6, 3);
                 },
                 [](Asm& a, uint32_t) {
                     for (int k = 0; k < 4; ++k) {
                         a.fmadd(3, 3, 1, 2);
                         a.fmul(4, 4, 1);
                         a.fadd(4, 4, 2);
                         a.fnmsub(5, 5, 1, 3);
                         a.fsub(6, 6, 5);
                         a.fmul(6, 6, 1);
                     }
                     a.stfd(3, 0, rOut);
                     a.stfd(4, 8, rOut);
                     a.stfd(5, 16, rOut);
                     a.stfd(6, 24, rOut);
                 },
                 nullptr});
    v.push_back({"syn_fp_single", nullptr, 0, "",
                 [](Data& d) {
                     d.PutF32(0, 0.9999f);
                     d.PutF32(4, 1e-4f);
                     d.PutF32(8, 1.0f);
                     d.outRead = 64;
                 },
                 [](Asm& a) {
                     a.lfs(1, 0, rPool);
                     a.lfs(2, 4, rPool);
                     a.lfs(3, 8, rPool);
                     a.fmr(4, 3);
                     a.fmr(5, 3);
                 },
                 [](Asm& a, uint32_t) {
                     for (int k = 0; k < 4; ++k) {
                         a.fmadds(3, 3, 1, 2);
                         a.fmuls(4, 4, 1);
                         a.fadds(4, 4, 2);
                         a.fmadds(5, 4, 3, 5);
                         a.fmuls(5, 5, 1);
                     }
                     a.stfs(3, 0, rOut);
                     a.stfs(4, 4, rOut);
                     a.stfs(5, 8, rOut);
                 },
                 nullptr});
    v.push_back({"syn_paired", nullptr, 0, "",
                 [](Data& d) {
                     d.PutF32(0, 0.999f);
                     d.PutF32(4, 0.998f);
                     d.PutF32(8, 1e-3f);
                     d.PutF32(12, 2e-3f);
                     d.PutF32(16, 1.0f);
                     d.PutF32(20, 2.0f);
                     d.outRead = 64;
                 },
                 [](Asm& a) {
                     a.psq_l(1, 0, rPool, 0, 0);
                     a.psq_l(2, 8, rPool, 0, 0);
                     a.psq_l(3, 16, rPool, 0, 0);
                     a.ps_merge10(4, 3, 3);
                 },
                 [](Asm& a, uint32_t) {
                     for (int k = 0; k < 4; ++k) {
                         a.ps_madd(3, 3, 1, 2);
                         a.ps_mul(4, 4, 1);
                         a.ps_add(4, 4, 2);
                         a.ps_merge10(5, 3, 4);
                         a.ps_madd(4, 5, 1, 4);
                     }
                     a.psq_st(3, 0, rOut, 0, 0);
                     a.psq_st(4, 8, rOut, 0, 0);
                 },
                 nullptr});
    v.push_back({"syn_ptr_chase", nullptr, 0, "",
                 [](Data& d) {
                     // 4096 nodes of 8 bytes {next, value} in one random cycle.
                     constexpr int n = 4096;
                     std::vector<int> perm(n);
                     for (int i = 0; i < n; ++i) perm[i] = i;
                     Rng r(16);
                     for (int i = n - 1; i > 0; --i) std::swap(perm[i], perm[r.Next() % (i + 1)]);
                     for (int i = 0; i < n; ++i) {
                         const int cur = perm[i], nxt = perm[(i + 1) % n];
                         d.Put32(8 * cur, kPool + 8 * nxt);
                         d.Put32(8 * cur + 4, static_cast<uint32_t>(r.Next()));
                     }
                 },
                 [](Asm& a) { a.mr(rChase, rPool); },
                 [](Asm& a, uint32_t) {
                     for (int k = 0; k < 8; ++k) {
                         a.lwz(4, 4, rChase);
                         a.lwz(rChase, 0, rChase);
                         a.add(rSum, rSum, 4);
                     }
                 },
                 nullptr});
    // Recursive fib(15) (1973 calls per iteration); the helper is the label bound in `helpers`.
    v.push_back({"syn_fib15", nullptr, 0, "", [](Data& d) { d.Ensure(16); }, none,
                 [](Asm& a, uint32_t) {
                     a.li(3, 15);
                     a.bl(0);  // label 0: fib (created first by the driver builder)
                     a.add(rSum, rSum, 3);
                 },
                 [](Asm& a) {
                     const int ret = a.Label();
                     a.Bind(0);
                     a.cmpwi(0, 3, 2);
                     a.blt(ret);
                     a.mflr(0);
                     a.stw(0, 4, 1);
                     a.stwu(1, -16, 1);
                     a.stw(31, 12, 1);
                     a.stw(30, 8, 1);
                     a.mr(31, 3);
                     a.addi(3, 3, -1);
                     a.bl(0);
                     a.mr(30, 3);
                     a.addi(3, 31, -2);
                     a.bl(0);
                     a.add(3, 3, 30);
                     a.lwz(30, 8, 1);
                     a.lwz(31, 12, 1);
                     a.addi(1, 1, 16);
                     a.lwz(0, 4, 1);
                     a.mtlr(0);
                     a.Bind(ret);
                     a.blr();
                 }});
    // Eight calls of a two-instruction leaf per iteration: the call / return path alone.
    v.push_back({"syn_call_leaf", nullptr, 0, "", [](Data& d) { d.Ensure(16); },
                 [](Asm& a) { a.li(3, 0); },
                 [](Asm& a, uint32_t) {
                     for (int k = 0; k < 8; ++k) a.bl(0);
                     a.add(rSum, rSum, 3);
                 },
                 [](Asm& a) {
                     a.Bind(0);
                     a.addi(3, 3, 1);
                     a.blr();
                 }});
    return v;
}

const std::vector<Spec>& Specs() {
    static const std::vector<Spec> specs = MakeSpecs();
    return specs;
}

uint32_t Resolve(const DolImage& dol, const Spec& s) {
    if (s.symbol) return dol.Symbol(s.symbol);
    return s.address;
}

}  // namespace

bool DolImage::Load(const std::string& dolPath, const std::string& mapPath, std::string* error) {
    if (!ReadAll(dolPath, file) || file.size() < 0x100) {
        if (error) *error = "cannot read " + dolPath;
        return false;
    }
    for (int i = 0; i < 18; ++i) {
        const uint32_t off = Be32(file, 4 * i), addr = Be32(file, 0x48 + 4 * i), size = Be32(file, 0x90 + 4 * i);
        if (size == 0 || static_cast<size_t>(off) + size > file.size()) continue;
        sections.push_back({addr, size, off, i < 7});
    }
    bssAddress = Be32(file, 0xD8);
    bssSize = Be32(file, 0xDC);
    entry = Be32(file, 0xE0);

    std::FILE* f = std::fopen(mapPath.c_str(), "r");
    if (!f) {
        if (error) *error = "cannot read " + mapPath;
        return false;
    }
    char line[1024];
    while (std::fgets(line, sizeof line, f)) {
        unsigned addr = 0;
        char name[900];
        if (std::sscanf(line, "%x %899s", &addr, name) == 2) symbols.emplace(name, addr);
    }
    std::fclose(f);

    // r2 / r13 from __init_registers: lis rX, hi ; ori rX, rX, lo (or addi).
    const uint32_t init = Symbol("__init_registers");
    uint32_t val[32] = {};
    for (const Section& s : sections) {
        if (!s.text || init < s.address || init >= s.address + s.size) continue;
        for (uint32_t k = 0; k < 64 && init + 4 * k < s.address + s.size; ++k) {
            const uint32_t w = Be32(file, s.offset + (init - s.address) + 4 * k);
            const uint32_t op = w >> 26, d = (w >> 21) & 31, a = (w >> 16) & 31, imm = w & 0xFFFF;
            if (op == 15 && a == 0) val[d] = imm << 16;
            else if (op == 24 && d == a) val[a] |= imm;
            else if (op == 14 && d == a && a != 0) val[d] += static_cast<uint32_t>(static_cast<int16_t>(imm));
            if (w == ppc::kBlr) break;
        }
    }
    r2 = val[2];
    r13 = val[13];
    if (r2 == 0 || r13 == 0) {
        if (error) *error = "could not find r2 / r13 in __init_registers";
        return false;
    }
    return true;
}

std::vector<WorkloadInfo> ListWorkloads(const DolImage& dol) {
    std::vector<WorkloadInfo> out;
    for (const Spec& s : Specs()) {
        WorkloadInfo w;
        w.name = s.name;
        const uint32_t t = Resolve(dol, s);
        w.kind = (s.symbol || s.address) ? "dol" : "synthetic";
        char buf[160];
        if (s.symbol) std::snprintf(buf, sizeof buf, "%s @ %08x", s.symbol, t);
        else if (s.address) std::snprintf(buf, sizeof buf, "%08x (%s)", t, s.source);
        else std::snprintf(buf, sizeof buf, "driver window");
        w.target = buf;
        out.push_back(w);
    }
    return out;
}

bool BuildWorkloadCase(const DolImage& dol, size_t index, uint32_t iterations, uint32_t caseId, oracle::Case& c,
                       std::string* error) {
    const Spec& s = Specs()[index];
    const uint32_t target = Resolve(dol, s);
    if ((s.symbol || s.address) && target == 0) {
        if (error) *error = std::string("symbol ") + s.symbol + " not in the MAP";
        return false;
    }
    Data data;
    s.data(data);
    if (data.pool.size() > kPoolSize) {
        if (error) *error = "pool too large";
        return false;
    }

    Asm a(oracle::kDefaultStart);
    a.Label();  // label 0: the workload's helper function (synthetic kernels), bound in `helpers`
    const int loop = a.Label();
    a.mflr(rLr);
    a.LoadImm(rN, iterations);
    a.LoadImm(rPool, kPool);
    a.LoadImm(rOut, kOut);
    a.li(rSum, 0);
    if (s.prologue) s.prologue(a);
    a.Bind(loop);
    a.rlwinm(rIdx8, rN, 3, 23, 28);
    s.body(a, target);
    a.addi(rN, rN, -1);
    a.cmpwi(0, rN, 0);
    a.bne(loop);
    a.mtlr(rLr);
    a.blr();
    if (s.helpers) s.helpers(a);
    if (!a.Finish() || a.words().size() > oracle::kMaxCodeWords) {
        if (error) *error = "driver does not assemble";
        return false;
    }

    c = oracle::Case{};
    c.id = caseId;
    c.name = s.name;
    c.start = oracle::kDefaultStart;
    c.code = a.words();
    c.init = oracle::RegState{};
    c.init.gpr[1] = kStackTop;
    c.init.gpr[2] = dol.r2;
    c.init.gpr[13] = dol.r13;
    c.init.lr = c.EndPc();
    c.init.msr = oracle::kDefaultMsr;

    // Memory: bss zero first (it spans the small-data sections), then every DOL section, the pool, OUT and stack.
    oracle::MemInit bss;
    bss.address = dol.bssAddress;
    bss.bytes.assign(dol.bssSize, 0);
    c.memInit.push_back(std::move(bss));
    for (const DolImage::Section& sec : dol.sections) {
        oracle::MemInit m;
        m.address = sec.address;
        m.bytes.assign(dol.file.begin() + sec.offset, dol.file.begin() + sec.offset + sec.size);
        c.memInit.push_back(std::move(m));
    }
    oracle::MemInit pool;
    pool.address = kPool;
    pool.bytes = data.pool;
    pool.bytes.resize((pool.bytes.size() + 3) & ~size_t{3}, 0);
    if (!pool.bytes.empty()) c.memInit.push_back(std::move(pool));
    oracle::MemInit out;
    out.address = kOut;
    out.bytes.assign(kOutSize, 0);
    c.memInit.push_back(std::move(out));
    oracle::MemInit stack;
    stack.address = kStackTop - kStackZero;
    stack.bytes.assign(kStackZero, 0);
    c.memInit.push_back(std::move(stack));

    // Compared: OUT, the stack top, and every writable DOL byte (the data sections after the text and bss).
    c.memRead.push_back({kOut, data.outRead});
    c.memRead.push_back({kStackTop - kStackRead, kStackRead});
    uint32_t lo = 0xFFFFFFFFu, hi = 0;
    for (const DolImage::Section& sec : dol.sections) {
        if (sec.text || sec.address < 0x80400000u) continue;  // ctors / dtors / rodata below the text end: read-only
        lo = std::min(lo, sec.address);
        hi = std::max(hi, sec.address + sec.size);
    }
    lo = std::min(lo, dol.bssAddress);
    hi = std::max(hi, dol.bssAddress + dol.bssSize);
    if (lo < hi) c.memRead.push_back({lo, (hi - lo + 3) & ~3u});
    return true;
}

std::vector<uint8_t> ExpectedOut(size_t index) {
    if (std::string(Specs()[index].name) == "CXUncompressLZ_8k") return g_lzOriginal;
    return {};
}

}  // namespace bench
