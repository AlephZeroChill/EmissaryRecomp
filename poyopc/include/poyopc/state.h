// PoyoPC: the guest CPU state of one PowerPC 750CL (Broadway) hardware thread.
//
// One flat, cache-line-aligned struct with fixed offsets: compiled code addresses every field relative to a pinned
// host register, so the layout is part of the code-generation contract (static_asserts below). Nothing here is a
// global: a State is owned by whoever runs guest code (one per guest thread / fiber).
#pragma once

#include <cstddef>
#include <cstdint>

namespace poyopc {

// A floating-point register as Dolphin keeps it: two IEEE double bit patterns. Scalar (double) instructions read and
// write ps0 (and leave ps1, as Brawl Online's Jit64 and JitArm64 do); single-precision scalar results are written to
// both; paired-single instructions use both lanes, each lane a double holding a value that was rounded to single.
struct alignas(16) Fpr {
    uint64_t ps0;
    uint64_t ps1;
};

// XER is kept split as Dolphin does: CA in its own byte (adde/addze/subfe read it, every carry form writes it),
// SO and OV in another (bit 1 SO, bit 0 OV), and the string-control bits.
inline constexpr uint8_t kXerOv = 0x1;
inline constexpr uint8_t kXerSo = 0x2;

// Condition register fields use the 64-bit "crv" encoding (Dolphin's ConditionRegister, with an exact SO):
//   LT  bit 62           GT  value > 0 (signed)
//   EQ  low 32 bits 0    SO  bit 59
// exactly Dolphin's ConditionRegister. A 32-bit compare stores (int64)a - (int64)b (sign- or zero-extended operands);
// a negative difference therefore reads LT|SO, as on Brawl Online's Jit64.
// Helpers: src/isa/cr.h.

struct alignas(64) State {
    // 0x000: integer registers. Compiled code biases its context register so these and the CR fields have short
    // displacements on both hosts.
    uint32_t gpr[32];  // 0x000
    int64_t cr[8];     // 0x080, crv encoding, cr0 first
    uint32_t lr;       // 0x0C0
    uint32_t ctr;      // 0x0C4
    uint32_t pc;       // 0x0C8: the next guest instruction whenever control is outside compiled code
    uint8_t xerCa;     // 0x0CC: 0 or 1
    uint8_t xerSoOv;   // 0x0CD: kXerSo | kXerOv
    uint8_t xerByteCount;  // 0x0CE: XER[25:31], lswx/stswx byte count
    uint8_t xerCmpByte;    // 0x0CF: XER[16:23]
    uint32_t fpscr;    // 0x0D0
    uint32_t msr;      // 0x0D4
    uint32_t gqr[8];   // 0x0D8..0x0F7
    uint32_t reserveAddress;  // 0x0F8: lwarx reservation (valid while `reserve` is 1)
    uint8_t reserve;          // 0x0FC
    uint8_t pad0[3];          // 0x0FD

    // 0x100: floating-point / paired-single registers.
    Fpr fpr[32];  // 0x100..0x2FF

    // 0x300: cold supervisor-level and timing registers. mfspr/mtspr of any SPR without a dedicated field above read
    // and write spr[n]; the engine exits to the embedder for SPRs with side effects (DEC, TB writes, HID2, WPAR...).
    uint32_t srr0;  // 0x300
    uint32_t srr1;  // 0x304
    uint32_t pad1[2];
    // Engine-private per-thread scratch (spill slots of compiled code, host stack bookkeeping). Embedders must not
    // touch it; it is not part of the architectural state and is not saved by snapshots.
    uint64_t scratch[160];  // 0x310..0x80F (layout: src/runtime/jit_abi.h)
    uint32_t spr[1024];     // 0x810
    uint32_t sr[16];        // 0x1810: segment registers (mfsr / mtsr)
};

// Architectural special-purpose register numbers used by mfspr/mtspr.
namespace spr {
inline constexpr uint32_t kXer = 1, kLr = 8, kCtr = 9, kDsisr = 18, kDar = 19, kDec = 22, kSdr1 = 25, kSrr0 = 26,
                          kSrr1 = 27, kTbl = 268, kTbu = 269, kSprg0 = 272, kEar = 282, kTblW = 284, kTbuW = 285,
                          kPvr = 287, kGqr0 = 912, kHid2 = 920, kWpar = 921, kDmaU = 922, kDmaL = 923, kHid0 = 1008,
                          kHid1 = 1009, kHid4 = 1011, kL2cr = 1017;
}  // namespace spr

static_assert(offsetof(State, gpr) == 0x000);
static_assert(offsetof(State, cr) == 0x080);
static_assert(offsetof(State, lr) == 0x0C0);
static_assert(offsetof(State, ctr) == 0x0C4);
static_assert(offsetof(State, pc) == 0x0C8);
static_assert(offsetof(State, xerCa) == 0x0CC);
static_assert(offsetof(State, xerSoOv) == 0x0CD);
static_assert(offsetof(State, fpscr) == 0x0D0);
static_assert(offsetof(State, msr) == 0x0D4);
static_assert(offsetof(State, gqr) == 0x0D8);
static_assert(offsetof(State, reserveAddress) == 0x0F8);
static_assert(offsetof(State, fpr) == 0x100);
static_assert(offsetof(State, srr0) == 0x300);
static_assert(offsetof(State, scratch) == 0x310);
static_assert(offsetof(State, spr) == 0x810);
static_assert(offsetof(State, sr) == 0x1810);

// The packed 32-bit XER (mfspr XER) from the split fields, and back.
constexpr uint32_t GetXer(const State& s) noexcept {
    return (uint32_t{(s.xerSoOv & kXerSo) != 0} << 31) | (uint32_t{(s.xerSoOv & kXerOv) != 0} << 30) |
           (uint32_t{s.xerCa & 1u} << 29) | (uint32_t{s.xerCmpByte} << 8) | (s.xerByteCount & 0x7Fu);
}
constexpr void SetXer(State& s, uint32_t xer) noexcept {
    s.xerSoOv = static_cast<uint8_t>(((xer >> 31) & 1u) ? kXerSo : 0) |
                static_cast<uint8_t>(((xer >> 30) & 1u) ? kXerOv : 0);
    s.xerCa = static_cast<uint8_t>((xer >> 29) & 1u);
    s.xerCmpByte = static_cast<uint8_t>(xer >> 8);
    s.xerByteCount = static_cast<uint8_t>(xer & 0x7Fu);
}

}  // namespace poyopc
