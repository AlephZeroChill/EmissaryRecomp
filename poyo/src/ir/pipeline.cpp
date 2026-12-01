// Unified IR optimization pipeline for Baseline (Tier 1) and Dragoon (Tier 2).
#include "ir/pipeline.h"

#include "ir/passes.h"

namespace poyo::ir {

PipelineResult RunPipeline(Function& f, Tier tier, const PipelineContext& ctx) {
    PipelineResult res;

    // 1. Baseline O(N) simplification (deferring FuseCompareBranches until after specialization).
    RunDefaultPasses(f, /*fuse=*/false);

    // 2. Scan raw GQR and SDA references before specialization so runtime can track unspecialized regions.
    for (const Block& b : f.blocks) {
        for (ValueId v : b.insts) {
            const Inst& in = f.insts[v];
            if (in.op != Op::LoadReg) continue;
            const Reg reg = static_cast<Reg>(in.imm);
            if (IsGqrReg(reg)) {
                const uint32_t g = static_cast<uint32_t>(reg) - static_cast<uint32_t>(Reg::Gqr0);
                res.rawGqrMask |= static_cast<uint8_t>(1u << g);
            } else if (reg == GprReg(2)) {
                res.rawSdaMask |= 1u;
            } else if (reg == GprReg(13)) {
                res.rawSdaMask |= 2u;
            }
        }
    }

    // 3. GQR specialization (both Baseline and Dragoon; runs unconditionally to fold intra-region mtspr GQR constants
    //    even when no entry GQR assumptions are known yet, e.g. during boot Precompile).
    res.gqrSpecialized = SpecializeGqr(f, ctx.gqr);
    const bool loweredPsq = res.gqrSpecialized != 0 && LowerFloatPsqK(f);

    if (tier == Tier::Dragoon) {
        // 4a. Dragoon (Tier 2): SDA specialization, interprocedural dead-on-call store elimination, and Dragoon passes.
        res.sdaSpecialized = SpecializeSda(f, ctx.sda);
        if (ctx.readWord) {
            res.deadCallStores = EliminateDeadCallStores(f, ctx.readWord, ctx.readUser, ctx.isHooked, ctx.hookUser);
        }
        const bool specialized = (res.gqrSpecialized | res.sdaSpecialized | res.deadCallStores) != 0;
        RunDragoonPasses(f, specialized);
    } else {
        // 4b. Baseline (Tier 1): re-run lightweight memory cleanup only if GQR specialization opened new float loads/stores.
        if (loweredPsq) {
            EliminateDeadCode(f);
            if (ForwardGuestMemory(f)) EliminateDeadCode(f);
            if (CoalesceStores(f)) EliminateDeadCode(f);
            if (CoalesceLoads(f)) EliminateDeadCode(f);
            if (PairMemoryOps(f)) EliminateDeadCode(f);
        }
        FuseCompareBranches(f);
    }

    return res;
}

}  // namespace poyo::ir
