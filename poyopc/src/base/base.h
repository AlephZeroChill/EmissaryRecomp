// PoyoPC base: attributes and tiny helpers every module may use. Keep this header skinny.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(_MSC_VER) && !defined(__clang__)
#error "PoyoPC builds with Clang (or clang-cl)"
#endif

#define POYO_FORCE_INLINE __attribute__((always_inline)) inline
#define POYO_NOINLINE __attribute__((noinline))
#define POYO_COLD __attribute__((cold, noinline))
#define POYO_LIKELY(x) __builtin_expect(!!(x), 1)
#define POYO_UNLIKELY(x) __builtin_expect(!!(x), 0)

#if defined(__x86_64__) || defined(_M_X64)
#define POYO_HOST_X64 1
#elif defined(__aarch64__) || defined(_M_ARM64)
#define POYO_HOST_A64 1
#else
#error "PoyoPC supports x86-64 and AArch64 hosts"
#endif

namespace poyopc {

[[noreturn]] void Fatal(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

template <typename To, typename From>
POYO_FORCE_INLINE To BitCast(const From& from) noexcept {
    static_assert(sizeof(To) == sizeof(From));
    return __builtin_bit_cast(To, from);
}

POYO_FORCE_INLINE uint16_t Bswap16(uint16_t v) noexcept { return __builtin_bswap16(v); }
POYO_FORCE_INLINE uint32_t Bswap32(uint32_t v) noexcept { return __builtin_bswap32(v); }
POYO_FORCE_INLINE uint64_t Bswap64(uint64_t v) noexcept { return __builtin_bswap64(v); }

constexpr uint64_t AlignUp(uint64_t v, uint64_t a) noexcept { return (v + a - 1) & ~(a - 1); }
constexpr uint64_t AlignDown(uint64_t v, uint64_t a) noexcept { return v & ~(a - 1); }

}  // namespace poyopc
