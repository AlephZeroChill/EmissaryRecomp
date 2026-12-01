// GQR specialization: quantized loads / stores (PsqLoad / PsqStore, whose GQR operand is a run-time value) become
// PsqLoadK / PsqStoreK (type and scale in the instruction) when the GQR's value is known at compile time, so the
// backends emit straight-line native code instead of a dispatch on the GQR.
//
// Two sources of a known value:
//   - an in-region constant (`li` / `lis` + `ori` then `mtspr GQRn`): always exact, no assumption;
//   - a LoadReg of GQRn (State's value) the runtime vouches for: the region then *assumes* State::gqr[n] equals the
//     runtime's current value and records that in Function::gqrMask / gqrAssumed. The runtime keeps the promise by
//     dropping the region whenever GQRn changes (runtime/gqr.cpp): compiled `mtspr GQRn` (its StoreReg of GQRn checks
//     the value against the runtime's table and calls into the runtime on a difference), the embedder writing State
//     (checked on every entry into compiled code and after every hook), IR stand-ins (same entry check). A region on
//     the host stack sees that through its validity byte when its call returns.
// So a LoadReg is only assumed where State's GQRn cannot have changed since the region was entered or its last call
// returned without the runtime noticing: a LoadReg at the start of a barrier-entry block (region entry, call
// continuation) before any barrier, or any LoadReg of a GQR the region never writes (no StoreReg of it). A LoadReg
// after a barrier in a region that writes GQRn is not (the region's own StoreReg before the barrier may have changed
// it, and nothing re-checks the validity byte after a barrier): those stay dynamic.
#pragma once

#include "ir/ir.h"

#include <cstdint>

namespace poyopc::ir {

struct GqrAssumption {
    uint8_t usable = 0;      // bit n: value[n] may be assumed for State::gqr[n]
    uint32_t value[8] = {};
};

// Rewrites the eligible PsqLoad / PsqStore in place (their GQR operand left to dead-code elimination), sets
// f.gqrMask / f.gqrAssumed to the assumptions used (gqrMask may be 0: only constants, or nothing to do) and returns
// how many instructions it rewrote.
uint32_t SpecializeGqr(Function& f, const GqrAssumption& assume);

// The PsqLoadK / PsqStoreK immediate for a GQR value: (W) | (type << 1) | (scale << 4) from its load half (bits 16-18,
// 24-29) or store half (bits 0-2, 8-13).
constexpr uint64_t PsqKImm(uint32_t gqr, bool load, bool w) {
    const uint32_t half = load ? gqr >> 16 : gqr;
    return (w ? 1u : 0u) | ((half & 7u) << 1) | (((half >> 8) & 0x3Fu) << 4);
}

}  // namespace poyopc::ir
