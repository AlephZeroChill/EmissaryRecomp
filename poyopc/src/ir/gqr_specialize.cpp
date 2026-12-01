// GQR specialization (gqr_specialize.h).
#include "ir/gqr_specialize.h"

#include <vector>

namespace poyopc::ir {

uint32_t SpecializeGqr(Function& f, const GqrAssumption& assume) {
    const uint32_t g0 = static_cast<uint32_t>(Reg::Gqr0);
    auto gqrOf = [&](const Inst& in) -> int {
        const uint32_t r = static_cast<uint32_t>(in.imm);
        return r >= g0 && r < g0 + 8 ? static_cast<int>(r - g0) : -1;
    };
    // GQRs the region writes, and the LoadRegs that read State's value at an entry or call continuation.
    uint8_t written = 0;
    bool any = false;
    std::vector<uint8_t> entryLike(f.insts.size(), 0);
    for (const Block& blk : f.blocks) {
        bool clean = blk.barrierEntry;
        for (ValueId v : blk.insts) {
            const Inst& in = f.insts[v];
            if (in.op == Op::StoreReg) {
                if (const int n = gqrOf(in); n >= 0) written |= static_cast<uint8_t>(1u << n);
            } else if (in.op == Op::LoadReg) {
                if (gqrOf(in) >= 0) entryLike[v] = clean;
            } else if (in.op == Op::PsqLoad || in.op == Op::PsqStore) {
                any = true;
            }
            if ((in.flags & kFlagBarrier) || (GetOpInfo(in.op).flags & kOpBarrier)) clean = false;
        }
    }
    f.gqrMask = 0;
    for (uint32_t& x : f.gqrAssumed) x = 0;
    if (!any) return 0;
    uint32_t rewritten = 0;
    for (const Block& blk : f.blocks) {
        for (ValueId v : blk.insts) {
            Inst& in = f.insts[v];
            if (in.op != Op::PsqLoad && in.op != Op::PsqStore) continue;
            const bool load = in.op == Op::PsqLoad;
            const ValueId g = load ? in.b : in.c;
            const Inst& gi = f.insts[g];
            uint32_t value;
            if (gi.op == Op::ConstI32) {
                value = static_cast<uint32_t>(gi.imm);
            } else if (gi.op == Op::LoadReg && gqrOf(gi) >= 0) {
                const int n = gqrOf(gi);
                const uint8_t bit = static_cast<uint8_t>(1u << n);
                if (!(assume.usable & bit) || ((written & bit) && !entryLike[g])) continue;
                value = assume.value[n];
                f.gqrMask |= bit;
                f.gqrAssumed[n] = value;
            } else {
                continue;  // a phi or a computed value: the GQR is dynamic here
            }
            const bool w = (in.imm & 1) != 0;
            in.imm = PsqKImm(value, load, w);
            if (load) {
                in.op = Op::PsqLoadK;
                in.b = kNoValue;
            } else {
                in.op = Op::PsqStoreK;
                in.c = kNoValue;
            }
            ++rewritten;
        }
    }
    return rewritten;
}

}  // namespace poyopc::ir
