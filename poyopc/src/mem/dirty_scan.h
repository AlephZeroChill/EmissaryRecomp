// PoyoPC: scanning the dirty map (internal to src/mem). The map is a byte per 64-byte granule, nearly all zero, and
// for the default snapshot ranges 1.75 MiB long, so the scan is a bandwidth problem: 64 map bytes (4 KiB of guest
// memory) are ORed together and tested with one compare; only nonzero blocks are expanded into a 64-bit mask, cleared
// (so clean cache lines are never written), and walked bit by bit. SSE2 is the x86-64 baseline; NEON on AArch64.
#pragma once

#include "base/base.h"

#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(POYO_HOST_X64)
#include <emmintrin.h>
#elif defined(POYO_HOST_A64)
#include <arm_neon.h>
#endif

namespace poyopc::dirty {

inline constexpr size_t kBlock = 64;  // map bytes per test

// Expands the 64 map bytes at p (known to hold a nonzero byte) into f(base + index) calls, ascending, and zeroes
// them.
template <typename F>
POYO_FORCE_INLINE void Expand64(uint8_t* p, size_t base, F& f) noexcept {
#if defined(POYO_HOST_X64)
    const __m128i zero = _mm_setzero_si128();
    const __m128i a = _mm_load_si128(reinterpret_cast<const __m128i*>(p));
    const __m128i b = _mm_load_si128(reinterpret_cast<const __m128i*>(p + 16));
    const __m128i c = _mm_load_si128(reinterpret_cast<const __m128i*>(p + 32));
    const __m128i d = _mm_load_si128(reinterpret_cast<const __m128i*>(p + 48));
    const uint64_t za = static_cast<uint32_t>(_mm_movemask_epi8(_mm_cmpeq_epi8(a, zero)));
    const uint64_t zb = static_cast<uint32_t>(_mm_movemask_epi8(_mm_cmpeq_epi8(b, zero)));
    const uint64_t zc = static_cast<uint32_t>(_mm_movemask_epi8(_mm_cmpeq_epi8(c, zero)));
    const uint64_t zd = static_cast<uint32_t>(_mm_movemask_epi8(_mm_cmpeq_epi8(d, zero)));
    uint64_t mask = ~(za | zb << 16 | zc << 32 | zd << 48);
    if (!mask) return;
    _mm_store_si128(reinterpret_cast<__m128i*>(p), zero);
    _mm_store_si128(reinterpret_cast<__m128i*>(p + 16), zero);
    _mm_store_si128(reinterpret_cast<__m128i*>(p + 32), zero);
    _mm_store_si128(reinterpret_cast<__m128i*>(p + 48), zero);
    while (mask) {
        f(base + static_cast<size_t>(__builtin_ctzll(mask)));
        mask &= mask - 1;
    }
#elif defined(POYO_HOST_A64)
    for (size_t q = 0; q < 4; ++q) {
        const uint8x16_t v = vld1q_u8(p + 16 * q);
        // 0xFF where nonzero, narrowed to a nibble per byte (the usual NEON movemask substitute).
        const uint8x8_t nib = vshrn_n_u16(vreinterpretq_u16_u8(vtstq_u8(v, v)), 4);
        uint64_t mask = vget_lane_u64(vreinterpret_u64_u8(nib), 0) & 0x8888888888888888ull;
        if (!mask) continue;
        vst1q_u8(p + 16 * q, vdupq_n_u8(0));
        while (mask) {
            f(base + q * 16 + static_cast<size_t>(__builtin_ctzll(mask) >> 2));
            mask &= mask - 1;
        }
    }
#endif
}

// Whether the 64 map bytes at p are all zero.
POYO_FORCE_INLINE bool AnyNonzero64(const uint8_t* p) noexcept {
#if defined(POYO_HOST_X64)
    const __m128i any = _mm_or_si128(_mm_or_si128(_mm_load_si128(reinterpret_cast<const __m128i*>(p)),
                                                  _mm_load_si128(reinterpret_cast<const __m128i*>(p + 16))),
                                     _mm_or_si128(_mm_load_si128(reinterpret_cast<const __m128i*>(p + 32)),
                                                  _mm_load_si128(reinterpret_cast<const __m128i*>(p + 48))));
    return _mm_movemask_epi8(_mm_cmpeq_epi8(any, _mm_setzero_si128())) != 0xFFFF;
#elif defined(POYO_HOST_A64)
    return vmaxvq_u8(vorrq_u8(vorrq_u8(vld1q_u8(p), vld1q_u8(p + 16)), vorrq_u8(vld1q_u8(p + 32), vld1q_u8(p + 48)))) != 0;
#endif
}

// Calls f(index) for every nonzero byte of map[0, bytes) in ascending order, and zeroes them. `bytes` is a multiple of
// kBlock and `map` is kBlock-aligned. The common case (all zero) tests 128 bytes per branch: the loop is bound by
// cache bandwidth only if its overhead per byte is tiny, and halving the branches also made it insensitive to code
// alignment (measured: 64 bytes per branch ran at 0.014 or 0.023 ms per 1.75 MiB depending on where it landed).
template <typename F>
POYO_FORCE_INLINE void ScanAndClear(uint8_t* map, size_t bytes, F&& f) noexcept {
    size_t i = 0;
    for (; i + 2 * kBlock <= bytes; i += 2 * kBlock) {
        uint8_t* p = map + i;
#if defined(POYO_HOST_X64)
        const __m128i* v = reinterpret_cast<const __m128i*>(p);
        const __m128i any = _mm_or_si128(
            _mm_or_si128(_mm_or_si128(_mm_load_si128(v), _mm_load_si128(v + 1)),
                         _mm_or_si128(_mm_load_si128(v + 2), _mm_load_si128(v + 3))),
            _mm_or_si128(_mm_or_si128(_mm_load_si128(v + 4), _mm_load_si128(v + 5)),
                         _mm_or_si128(_mm_load_si128(v + 6), _mm_load_si128(v + 7))));
        if (POYO_LIKELY(_mm_movemask_epi8(_mm_cmpeq_epi8(any, _mm_setzero_si128())) == 0xFFFF)) continue;
#elif defined(POYO_HOST_A64)
        const uint8x16_t any =
            vorrq_u8(vorrq_u8(vorrq_u8(vld1q_u8(p), vld1q_u8(p + 16)), vorrq_u8(vld1q_u8(p + 32), vld1q_u8(p + 48))),
                     vorrq_u8(vorrq_u8(vld1q_u8(p + 64), vld1q_u8(p + 80)), vorrq_u8(vld1q_u8(p + 96), vld1q_u8(p + 112))));
        if (POYO_LIKELY(vmaxvq_u8(any) == 0)) continue;
#endif
        Expand64(p, i, f);
        Expand64(p + kBlock, i + kBlock, f);
    }
    if (i < bytes && AnyNonzero64(map + i)) Expand64(map + i, i, f);
}

// The same contract without SIMD (reference for tests).
template <typename F>
void ScanAndClearScalar(uint8_t* map, size_t bytes, F&& f) noexcept {
    for (size_t i = 0; i < bytes; i += 8) {
        uint64_t word;
        std::memcpy(&word, map + i, 8);
        if (!word) continue;
        for (size_t j = 0; j < 8; ++j)
            if (map[i + j]) {
                map[i + j] = 0;
                f(i + j);
            }
    }
}

}  // namespace poyopc::dirty
