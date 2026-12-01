// Operand generators for the quantized load / store tests (x86-64 and AArch64 backends against the IR interpreter):
// register values that land on the interesting points of a (type, scale) pair after the store's CVTSD2SS and
// multiply by 2^scale (integer and half-integer boundaries, the type's limits, the int32 limits, single rounding
// boundaries, denormals, infinities, NaNs of both kinds), and guest words whose singles cover every class.
#pragma once

#include "ir_test_support.h"

#include <cstdint>
#include <cstring>

namespace psq_test {

using poyo_test_ir::Rng;

inline int Scale6(uint32_t scale) { return (scale & 0x20u) ? static_cast<int>(scale & 0x3Fu) - 64 : static_cast<int>(scale & 0x3Fu); }

inline uint64_t Bits(double d) {
    uint64_t b;
    std::memcpy(&b, &d, 8);
    return b;
}

// 2^e as a double (|e| < 1000).
inline double Pow2(int e) {
    const uint64_t b = static_cast<uint64_t>(1023 + e) << 52;
    double d;
    std::memcpy(&d, &b, 8);
    return d;
}

inline const uint64_t kSpecialF64[] = {
    0x0000000000000000ull, 0x8000000000000000ull, 0x0000000000000001ull, 0x800FFFFFFFFFFFFFull,
    0x3810000000000000ull, 0x380FFFFFE0000000ull, 0x36A0000000000000ull, 0xB690000000000000ull,  // single limits
    0x7FF0000000000000ull, 0xFFF0000000000000ull, 0x7FF8000000000000ull, 0xFFF8000000000000ull,
    0x7FF0000000000001ull, 0xFFF4000000000123ull, 0x7FF00000E0000000ull,                          // NaNs (sNaN too)
    0x47EFFFFFE0000000ull, 0x47EFFFFFF0000000ull, 0xC7EFFFFFF0000000ull, 0x7FEFFFFFFFFFFFFFull,  // overflow edges
    0x41E0000000000000ull, 0xC1E0000000000000ull, 0x41DFFFFFFFC00000ull, 0xC1E0000000200000ull,  // +-2^31
    0x40EFFFE000000000ull, 0x40EFFFF000000000ull, 0x40F0000000000000ull,                          // 65535, .5, 65536
    0x3FF0000000000000ull, 0xBFF0000000000000ull, 0x3FE0000000000000ull, 0xBFE0000000000000ull,
};
inline constexpr uint32_t kNSpecialF64 = sizeof kSpecialF64 / sizeof kSpecialF64[0];

// A register value for a store of (type, scale): mostly k * 2^-scale near an integer boundary (so 2^scale * the single
// lands on n, n +- tiny, n + 0.5 ...), with low bits that the double -> single rounding sees.
inline uint64_t StoreValue(Rng& rng, uint32_t scale) {
    const int s = Scale6(scale);
    switch (rng.Below(10)) {
        case 0: return kSpecialF64[rng.Below(kNSpecialF64)];
        case 1: return rng.Next();
        case 2: return (rng.Next() & 0x800FFFFFFFFFFFFFull) | (uint64_t{0x360 + rng.Below(0x30)} << 52);  // tiny singles
        default: {
            static const int32_t kAround[] = {0, 1, -1, 127, 128, -128, -129, 255, 256, 32767, 32768, -32768, -32769,
                                              65535, 65536, 70000, -70000, 2147483647, -2147483647 - 1};
            const double base = rng.Chance(50) ? static_cast<double>(kAround[rng.Below(sizeof kAround / 4)])
                                               : static_cast<double>(static_cast<int32_t>(rng.Below(140000)) - 70000);
            static const double kFrac[] = {0.0, 0.5, -0.5, 0.25, 0.75, 0.9999999, -0.9999999, 0.49999997, 1e-9};
            const double v = (base + kFrac[rng.Below(sizeof kFrac / sizeof kFrac[0])]) * Pow2(-s);
            uint64_t b = Bits(v);
            if (rng.Chance(50)) b ^= rng.Next() & 0x1FFFFFFFull;  // below single precision: the rounding decides
            if (rng.Chance(10)) b ^= 0x8000000000000000ull;
            return b;
        }
    }
}

// A big-endian guest word for loads: singles of every class, or plain integers.
inline uint32_t LoadWord(Rng& rng) {
    static const uint32_t kSingles[] = {0x00000000u, 0x80000000u, 0x00000001u, 0x807FFFFFu, 0x00800000u, 0x3F800000u,
                                        0xBF800000u, 0x7F7FFFFFu, 0x7F800000u, 0xFF800000u, 0x7FC00000u, 0xFFC00001u,
                                        0x7F800001u, 0xFFBFFFFFu, 0x7FA00000u, 0x00007FFFu, 0x0000FF80u, 0x80FF7F01u};
    if (rng.Chance(30)) return kSingles[rng.Below(sizeof kSingles / 4)];
    return static_cast<uint32_t>(rng.Next());
}

}  // namespace psq_test
