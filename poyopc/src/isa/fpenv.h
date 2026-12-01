// PoyoPC: the host floating-point environment mirrors the guest FPSCR, as Dolphin does: FPSCR[RN] -> the host rounding
// mode, FPSCR[NI] -> flush-to-zero of results. Everything in isa/fp.h assumes it.
//   x86-64:  MXCSR = 0x1F80 (exceptions masked) | RC | FTZ, exactly Dolphin's (x64FPURoundMode.cpp SetSIMDMode,
//            Jit64's s_fpscr_to_mxcsr). No DAZ: Dolphin never sets it, so denormal inputs are used as they are.
//   AArch64: FPCR.RMode from RN; the FZ bit of these values is virtual (a thread-local read by isa/fp.cpp, which
//            applies x86's FTZ in software): the hardware FZ stays clear because AArch64's FZ also flushes inputs
//            and decides tininess before rounding, unlike x86. AH/FIZ (FEAT_AFP) stay clear. Compiled AArch64 code
//            that does FP arithmetic itself must apply the same software flush under NI (fp_internal.h).
#pragma once

#include "base/base.h"

#include <cstdint>
#if POYO_HOST_X64
#include <xmmintrin.h>
#endif

namespace poyopc::isa {

#if POYO_HOST_X64

inline uint32_t GetHostFpControl() noexcept { return _mm_getcsr(); }
inline void SetHostFpControl(uint32_t value) noexcept { _mm_setcsr(value); }
inline uint32_t HostFpControlFor(uint32_t fpscr, uint32_t current) noexcept {
    // FPSCR[RN] 0 nearest, 1 zero, 2 +inf, 3 -inf -> MXCSR.RC 00 nearest, 11 zero, 10 up, 01 down.
    static constexpr uint32_t kRc[4] = {0u << 13, 3u << 13, 2u << 13, 1u << 13};
    return (current & 0x3Fu) | 0x1F80u | kRc[fpscr & 3u] | ((fpscr & 4u) ? 0x8000u : 0u);
}
inline void ApplyFpscr(uint32_t fpscr) noexcept {
    const uint32_t cur = GetHostFpControl();
    const uint32_t want = HostFpControlFor(fpscr, cur);
    if (want != cur) SetHostFpControl(want);
}

#else

uint32_t GetHostFpControl() noexcept;            // MXCSR / FPCR (low 32 bits)
void SetHostFpControl(uint32_t value) noexcept;  // raw
uint32_t HostFpControlFor(uint32_t fpscr, uint32_t current) noexcept;  // `current` with RN and NI from fpscr
void ApplyFpscr(uint32_t fpscr) noexcept;        // SetHostFpControl(HostFpControlFor(fpscr, GetHostFpControl()))

#endif

// Applies a guest FPSCR for a scope and restores the host's own environment after.
class FpEnvScope {
public:
    explicit FpEnvScope(uint32_t fpscr) noexcept : saved_(GetHostFpControl()) { ApplyFpscr(fpscr); }
    ~FpEnvScope() {
        if (GetHostFpControl() != saved_) SetHostFpControl(saved_);
    }
    FpEnvScope(const FpEnvScope&) = delete;
    FpEnvScope& operator=(const FpEnvScope&) = delete;

private:
    uint32_t saved_;
};

}  // namespace poyopc::isa
