// Unified IR optimization pipeline for Baseline (Tier 1) and Dragoon (Tier 2) compilation.
// Shared by Runtime on-demand compilation, background Precompile/Dragoon workers, and CLI tools (poyo_dump) so
// every entry point runs the exact same pass sequence and specialization order.
#pragma once

#include "ir/dragoon.h"
#include "ir/gqr_specialize.h"
#include "ir/ir.h"
#include "poyo/state.h"

#include <cstdint>

namespace poyo::ir {

struct PipelineContext {
    GqrAssumption gqr;
    SdaAssumption sda;
    ReadGuestWordFn readWord = nullptr;
    void* readUser = nullptr;
    IsHookedPcFn isHooked = nullptr;
    void* hookUser = nullptr;
};

struct PipelineResult {
    uint8_t rawGqrMask = 0;         // GQRs referenced by PsqLoad/PsqStore before specialization
    uint8_t rawSdaMask = 0;         // SDA regs (bit 0 = r2, bit 1 = r13) loaded before specialization
    uint32_t gqrSpecialized = 0;    // PsqLoad/PsqStore ops specialized to PsqLoadK/PsqStoreK
    uint32_t sdaSpecialized = 0;    // LoadReg(r2/r13) ops replaced with constants
    uint32_t deadCallStores = 0;    // StoreReg ops dropped by Dragoon interprocedural DSE
};

// Runs the full IR pipeline for `tier` (Baseline or Dragoon), ending with FuseCompareBranches.
// Does not verify `f`; callers in Debug builds call ir::Verify(f).
PipelineResult RunPipeline(Function& f, Tier tier, const PipelineContext& ctx = {});

}  // namespace poyo::ir
