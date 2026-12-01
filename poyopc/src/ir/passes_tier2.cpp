// Tier 2 IR optimization passes (passes_tier2.h).
#include "ir/passes_tier2.h"

#include "ir/analysis.h"
#include "ir/gqr_specialize.h"
#include "ir/passes.h"
#include "isa/decode.h"
#include "mem/guest_map.h"
#include "mem/layout.h"

#include <algorithm>
#include <cstdint>
#include <unordered_map>
#include <utility>
#include <vector>

namespace poyopc::ir {
namespace {

// Applies a ValueId -> ValueId replacement map (chasing chains) across all instructions, phis, and removes
// replaced instructions from their blocks.
void ApplyMap(Function& f, std::vector<ValueId>& repl) {
    auto resolve = [&](ValueId v) -> ValueId {
        if (v == kNoValue) return kNoValue;
        ValueId cur = v;
        while (repl[cur] != cur) cur = repl[cur];
        ValueId p = v;
        while (repl[p] != cur) {
            ValueId next = repl[p];
            repl[p] = cur;
            p = next;
        }
        return cur;
    };
    for (Block& b : f.blocks) {
        size_t out = 0;
        for (ValueId v : b.insts) {
            if (repl[v] != v) continue;
            Inst& in = f.insts[v];
            if (in.op == Op::Phi) {
                for (uint32_t i = 0; i < in.a; ++i) {
                    ValueId& arg = f.phiArgs[in.imm + i];
                    arg = resolve(arg);
                }
            } else {
                const OpInfo& info = GetOpInfo(in.op);
                if (info.numOperands >= 1 && info.operands[0] != OperandKind::Block) in.a = resolve(in.a);
                if (info.numOperands >= 2 && info.operands[1] != OperandKind::Block) in.b = resolve(in.b);
                if (info.numOperands >= 3 && info.operands[2] != OperandKind::Block) in.c = resolve(in.c);
            }
            b.insts[out++] = v;
        }
        b.insts.resize(out);
    }
}

bool ModifiesFpEnv(const Inst& in) {
    return in.op == Op::SyncFpEnv || in.op == Op::Call || in.op == Op::CallIndirect || in.op == Op::Interp ||
           in.op == Op::CallHelper || (in.flags & kFlagBarrier) || (GetOpInfo(in.op).flags & kOpBarrier);
}

bool WritesGuestMemory(const Inst& in) {
    if ((in.flags & kFlagBarrier) || (GetOpInfo(in.op).flags & kOpBarrier)) return true;
    if (StoreBytes(in.op) != 0) return true;
    switch (in.op) {
        case Op::PsqStore:
        case Op::PsqStoreK:
        case Op::Dcbz:
        case Op::Icbi:
        case Op::DcbFlush:
        case Op::Call:
        case Op::CallIndirect:
        case Op::CallHelper:
        case Op::Interp:
            return true;
        default:
            return false;
    }
}

bool DependsOnFpRounding(Op op) {
    switch (op) {
        case Op::FAdd: case Op::FSub: case Op::FMul: case Op::FDiv:
        case Op::FAddS: case Op::FSubS: case Op::FMulS: case Op::FDivS:
        case Op::FMadd: case Op::FMsub: case Op::FNmadd: case Op::FNmsub:
        case Op::FMaddS: case Op::FMsubS: case Op::FNmaddS: case Op::FNmsubS:
        case Op::FRsp: case Op::FRes: case Op::FRsqrte:
        case Op::FCtiw: case Op::FCtiwz: case Op::DoubleToSingle:
        case Op::PsAdd: case Op::PsSub: case Op::PsMul: case Op::PsDiv:
        case Op::PsMadd: case Op::PsMsub: case Op::PsNmadd: case Op::PsNmsub:
        case Op::PsMadds0: case Op::PsMadds1: case Op::PsMuls0: case Op::PsMuls1:
        case Op::PsSum0: case Op::PsSum1: case Op::PsRes: case Op::PsRsqrte:
            return true;
        default:
            return false;
    }
}

bool IsExpensiveForGvn(Op op) {
    switch (op) {
        case Op::LoadGuard:
        case Op::Mul: case Op::MulHS: case Op::MulHU:
        case Op::SingleToDouble: case Op::DoubleToSingle:
        case Op::FAdd: case Op::FSub: case Op::FMul: case Op::FDiv:
        case Op::FAddS: case Op::FSubS: case Op::FMulS: case Op::FDivS:
        case Op::FMadd: case Op::FMsub: case Op::FNmadd: case Op::FNmsub:
        case Op::FMaddS: case Op::FMsubS: case Op::FNmaddS: case Op::FNmsubS:
        case Op::FRsp: case Op::FRes: case Op::FRsqrte:
        case Op::FCtiw: case Op::FCtiwz: case Op::CmpF:
        case Op::PsAdd: case Op::PsSub: case Op::PsMul: case Op::PsDiv:
        case Op::PsMadd: case Op::PsMsub: case Op::PsNmadd: case Op::PsNmsub:
        case Op::PsMadds0: case Op::PsMadds1: case Op::PsMuls0: case Op::PsMuls1:
        case Op::PsSum0: case Op::PsSum1: case Op::PsRes: case Op::PsRsqrte:
        case Op::PsCmp0: case Op::PsCmp1:
            return true;
        default:
            return false;
    }
}

bool IsGvnEligible(const Inst& in, bool fpEnvChanges) {
    if (in.flags & (kFlagSideEffect | kFlagBarrier)) return false;
    if (!IsExpensiveForGvn(in.op)) return false;
    if (fpEnvChanges && DependsOnFpRounding(in.op)) return false;
    return true;
}

struct GvnKey {
    Op op;
    Type type;
    ValueId a, b, c;
    uint64_t imm;
    bool operator==(const GvnKey& o) const {
        return op == o.op && type == o.type && a == o.a && b == o.b && c == o.c && imm == o.imm;
    }
};

struct GvnKeyHash {
    size_t operator()(const GvnKey& k) const noexcept {
        uint64_t h = static_cast<uint64_t>(k.op) * 0x9E3779B97F4A7C15ull;
        h ^= (static_cast<uint64_t>(k.type) << 48) ^ (uint64_t{k.a} << 24) ^ k.b;
        h *= 0xBF58476D1CE4E5B9ull;
        h ^= (uint64_t{k.c} << 32) ^ k.imm;
        h ^= h >> 30;
        h *= 0x94D049BB133111EBull;
        return static_cast<size_t>(h ^ (h >> 31));
    }
};

struct RootOffset {
    ValueId root = kNoValue;
    uint32_t off = 0;
};
constexpr ValueId kConstRoot = kNoValue;

RootOffset ResolveAddr(const Function& f, ValueId v) {
    uint32_t off = 0;
    for (int depth = 0; depth < 8 && v != kNoValue; ++depth) {
        const Inst& in = f.insts[v];
        if (in.op == Op::ConstI32) return {kConstRoot, off + static_cast<uint32_t>(in.imm)};
        if (in.op == Op::Add) {
            if (f.insts[in.b].op == Op::ConstI32) {
                off += static_cast<uint32_t>(f.insts[in.b].imm);
                v = in.a;
                continue;
            }
            if (f.insts[in.a].op == Op::ConstI32) {
                off += static_cast<uint32_t>(f.insts[in.a].imm);
                v = in.b;
                continue;
            }
        } else if (in.op == Op::Sub && f.insts[in.b].op == Op::ConstI32) {
            off -= static_cast<uint32_t>(f.insts[in.b].imm);
            v = in.a;
            continue;
        }
        break;
    }
    return {v, off};
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------------
// Dominator-tree GVN

bool GlobalValueNumbering(Function& f) {
    const uint32_t nb = static_cast<uint32_t>(f.blocks.size());
    const uint32_t nv = static_cast<uint32_t>(f.insts.size());
    if (nb == 0 || nv == 0) return false;

    bool fpEnvChanges = false;
    for (const Block& b : f.blocks)
        for (ValueId v : b.insts)
            if (ModifiesFpEnv(f.insts[v])) fpEnvChanges = true;

    const Dominators dom = ComputeDominators(f);
    // Assign each block a unique barrier-entry region (kMixed when reachable from multiple barrier-entry blocks,
    // e.g. a merge of a Call continuation and a non-Call branch). A value defined in region R may only be reused
    // in another block of the exact same non-mixed region R, guaranteeing no path from def to use crosses a Call.
    constexpr uint32_t kUnset = 0xFFFFFFFEu;
    constexpr uint32_t kMixed = 0xFFFFFFFFu;
    std::vector<uint32_t> barrierReg(nb, kUnset);
    const std::vector<BlockId> rpo = ReversePostOrder(f);
    for (BlockId b : rpo) {
        if (b == 0 || f.blocks[b].barrierEntry) barrierReg[b] = b;
    }
    for (bool ch = true; ch;) {
        ch = false;
        for (BlockId b : rpo) {
            if (b == 0 || f.blocks[b].barrierEntry) continue;
            uint32_t r = barrierReg[b];
            for (BlockId p : f.blocks[b].preds) {
                const uint32_t pr = barrierReg[p];
                if (pr == kUnset) continue;
                if (r == kUnset)
                    r = pr;
                else if (r != pr)
                    r = kMixed;
            }
            if (r != barrierReg[b]) {
                barrierReg[b] = r;
                ch = true;
            }
        }
    }

    std::vector<std::vector<BlockId>> children(nb);
    for (BlockId b = 1; b < nb; ++b) {
        if (dom.idom[b] != kNoBlock) children[dom.idom[b]].push_back(b);
    }

    std::vector<ValueId> repl(nv);
    for (ValueId v = 0; v < nv; ++v) repl[v] = v;
    auto resolve = [&](ValueId v) -> ValueId {
        if (v == kNoValue) return kNoValue;
        while (repl[v] != v) v = repl[v];
        return v;
    };

    std::unordered_map<GvnKey, ValueId, GvnKeyHash> table;
    table.reserve(nv);
    struct Undo {
        GvnKey key;
        bool hadPrev;
        ValueId prev;
    };
    std::vector<Undo> undoStack;
    bool changed = false;

    struct Frame {
        BlockId b;
        size_t undoMark;
        uint32_t nextChild;
        bool entered;
        bool swappedTable;
        std::unordered_map<GvnKey, ValueId, GvnKeyHash> savedTable;
    };
    std::vector<Frame> stack;
    stack.push_back({0, 0, 0, false, false, {}});

    while (!stack.empty()) {
        Frame& fr = stack.back();
        if (!fr.entered) {
            fr.entered = true;
            // Start a fresh GVN scope whenever entering a different or mixed barrier-entry region.
            if (fr.b != 0) {
                const uint32_t myReg = barrierReg[fr.b];
                const uint32_t parReg = dom.idom[fr.b] != kNoBlock ? barrierReg[dom.idom[fr.b]] : kMixed;
                if (myReg == kMixed || myReg != parReg) {
                    fr.swappedTable = true;
                    fr.savedTable.swap(table);
                }
            }
            fr.undoMark = undoStack.size();
            for (ValueId v : f.blocks[fr.b].insts) {
                const Inst& in = f.insts[v];
                if (!IsGvnEligible(in, fpEnvChanges)) continue;
                const OpInfo& info = GetOpInfo(in.op);
                ValueId a = (info.numOperands >= 1 && info.operands[0] != OperandKind::Block) ? resolve(in.a) : kNoValue;
                ValueId b = (info.numOperands >= 2 && info.operands[1] != OperandKind::Block) ? resolve(in.b) : kNoValue;
                ValueId c = (info.numOperands >= 3 && info.operands[2] != OperandKind::Block) ? resolve(in.c) : kNoValue;
                if ((info.flags & kOpCommutative) && info.numOperands == 2 && a > b) std::swap(a, b);
                const GvnKey key{in.op, in.type, a, b, c, in.imm};
                auto it = table.find(key);
                if (it != table.end()) {
                    repl[v] = it->second;
                    changed = true;
                } else {
                    table.emplace(key, v);
                    undoStack.push_back({key, false, kNoValue});
                }
            }
        }
        if (fr.nextChild < children[fr.b].size()) {
            const BlockId child = children[fr.b][fr.nextChild++];
            stack.push_back({child, 0, 0, false, false, {}});
        } else {
            const size_t mark = fr.undoMark;
            while (undoStack.size() > mark) {
                const Undo& u = undoStack.back();
                if (u.hadPrev)
                    table[u.key] = u.prev;
                else
                    table.erase(u.key);
                undoStack.pop_back();
            }
            if (fr.swappedTable) table.swap(fr.savedTable);
            stack.pop_back();
        }
    }

    if (changed) ApplyMap(f, repl);
    return changed;
}

// ---------------------------------------------------------------------------------------------------------------
// Natural-loop LICM

bool HoistLoopInvariantsOnce(Function& f, bool& didSplit) {
    didSplit = false;
    const uint32_t nb = static_cast<uint32_t>(f.blocks.size());
    if (nb < 2) return false;

    const Dominators dom = ComputeDominators(f);
    // Group backedges by header.
    std::vector<std::vector<BlockId>> latches(nb);
    bool anyLoop = false;
    for (BlockId b = 0; b < nb; ++b) {
        if (!dom.Reachable(b)) continue;
        BlockId succ[2];
        const uint32_t n = Successors(f, b, succ);
        for (uint32_t i = 0; i < n; ++i) {
            if (dom.Dominates(succ[i], b)) {
                latches[succ[i]].push_back(b);
                anyLoop = true;
            }
        }
    }
    if (!anyLoop) return false;

    // Identify single-use Add(x, ConstI32) feeding only plain loads/stores so we don't break address fusion.
    const std::vector<uint32_t> uses = UseCounts(f);
    std::vector<uint8_t> addrOnly(f.insts.size(), 0);
    for (const Block& b : f.blocks) {
        for (ValueId v : b.insts) {
            const Inst& in = f.insts[v];
            if (IsPlainMemoryOp(in.op) && in.a != kNoValue && uses[in.a] == 1) {
                const Inst& ai = f.insts[in.a];
                if (ai.op == Op::Add && (f.insts[ai.a].op == Op::ConstI32 || f.insts[ai.b].op == Op::ConstI32))
                    addrOnly[in.a] = 1;
            }
        }
    }

    // Build natural loops and sort innermost first (by loop size ascending) so inner invariants can hoist out
    // through outer loops too.
    struct Loop {
        BlockId header;
        std::vector<BlockId> blocks;
        std::vector<BlockId> loopLatches;
    };
    std::vector<Loop> loops;
    std::vector<uint8_t> mark(nb, 0);
    for (BlockId h = 1; h < nb; ++h) {  // skip header == 0 (entry block has no preheader)
        if (latches[h].empty()) continue;
        std::fill(mark.begin(), mark.end(), 0);
        mark[h] = 1;
        std::vector<BlockId> work;
        for (BlockId l : latches[h]) {
            if (!mark[l]) {
                mark[l] = 1;
                work.push_back(l);
            }
        }
        while (!work.empty()) {
            const BlockId x = work.back();
            work.pop_back();
            for (BlockId p : f.blocks[x].preds) {
                if (dom.Reachable(p) && !mark[p]) {
                    mark[p] = 1;
                    work.push_back(p);
                }
            }
        }
        Loop lp;
        lp.header = h;
        lp.loopLatches = latches[h];
        for (BlockId b = 0; b < nb; ++b)
            if (mark[b]) lp.blocks.push_back(b);
        loops.push_back(std::move(lp));
    }
    if (loops.empty()) return false;
    std::sort(loops.begin(), loops.end(), [](const Loop& a, const Loop& b) { return a.blocks.size() < b.blocks.size(); });

    const Placement place = ComputePlacement(f);
    std::vector<BlockId> valBlock = place.block;
    bool changed = false;

    for (const Loop& lp : loops) {
        const uint32_t curNb = static_cast<uint32_t>(f.blocks.size());
        std::vector<uint8_t> inLoop(curNb, 0);
        for (BlockId b : lp.blocks) inLoop[b] = 1;

        // Find unique outside predecessor of lp.header.
        BlockId outsidePred = kNoBlock;
        uint32_t outsideCount = 0;
        for (BlockId p : f.blocks[lp.header].preds) {
            if (p < curNb && !inLoop[p]) {
                outsidePred = p;
                ++outsideCount;
            }
        }
        if (outsideCount != 1 || outsidePred == kNoBlock) continue;
        const Inst& predTerm = f.insts[f.blocks[outsidePred].insts.back()];
        const bool canDirectPreheader = (predTerm.op == Op::Jump);
        const bool canSplitPreheader =
            (predTerm.op == Op::Branch &&
             ((static_cast<BlockId>(predTerm.imm) == lp.header) != (static_cast<BlockId>(predTerm.imm >> 32) == lp.header)));
        if (!canDirectPreheader && !canSplitPreheader) continue;

        bool hasMemWrite = false;
        bool hasFpEnvMod = false;
        bool hasBarrierEntry = false;
        for (BlockId b : lp.blocks) {
            if (f.blocks[b].barrierEntry) hasBarrierEntry = true;
            for (ValueId v : f.blocks[b].insts) {
                const Inst& in = f.insts[v];
                if (WritesGuestMemory(in)) hasMemWrite = true;
                if (ModifiesFpEnv(in)) hasFpEnvMod = true;
            }
        }
        // Values cannot be live across a Call into a barrier-entry block (verify.cpp): skip loops containing Calls.
        if (hasBarrierEntry) continue;

        // Order loop blocks in RPO so definitions precede uses within the loop.
        std::vector<BlockId> loopRpo = lp.blocks;
        std::sort(loopRpo.begin(), loopRpo.end(),
                  [&](BlockId a, BlockId b) { return dom.rpoIndex[a] < dom.rpoIndex[b]; });

        // Precompute which loop blocks dominate ALL latches (guaranteed to execute every iteration).
        std::vector<uint8_t> domAllLatches(curNb, 0);
        for (BlockId b : loopRpo) {
            bool ok = true;
            for (BlockId l : lp.loopLatches) {
                if (!dom.Dominates(b, l)) {
                    ok = false;
                    break;
                }
            }
            domAllLatches[b] = ok ? 1 : 0;
        }

        auto isConstOp = [&](ValueId opnd) -> bool {
            if (opnd == kNoValue) return false;
            const Op op = f.insts[opnd].op;
            return op == Op::ConstI32 || op == Op::ConstI64 || op == Op::ConstF64;
        };

        auto isInvariant = [&](ValueId opnd) -> bool {
            if (opnd == kNoValue) return true;
            if (isConstOp(opnd)) return true;
            const BlockId b = valBlock[opnd];
            return b == kNoBlock || b >= curNb || !inLoop[b];
        };

        auto canHoist = [&](BlockId b, ValueId v, uint32_t generalHoisted) -> bool {
            const Inst& in = f.insts[v];
            if (in.flags & (kFlagSideEffect | kFlagBarrier)) return false;
            if (in.op == Op::Phi || in.op == Op::LoadReg || in.op == Op::RegionValid || in.op == Op::StoreGuard)
                return false;
            // Don't hoist standalone constants (hoisted on demand when a hoisted op uses them), fused address Adds,
            // or slow Div*.
            if (isConstOp(v)) return false;
            if (in.op == Op::DivS || in.op == Op::DivU) return false;
            if (v < addrOnly.size() && addrOnly[v]) return false;

            const bool isMemLoad = LoadBytes(in.op) != 0;
            if (isMemLoad) {
                if (hasMemWrite || !domAllLatches[b]) return false;
            } else if (in.op == Op::LoadGuard) {
                // Always safe & pure (64 KiB read-only mirror).
            } else {
                // Only hoist expensive pure ops (avoid extending live ranges of 1-cycle ALU ops across loops).
                if (!IsExpensiveForGvn(in.op)) return false;
                if (hasFpEnvMod && DependsOnFpRounding(in.op)) return false;
                if (generalHoisted >= 6) return false;
            }

            ValueId ops[3];
            const uint32_t n = ValueOperands(in, ops);
            for (uint32_t i = 0; i < n; ++i)
                if (!isInvariant(ops[i])) return false;
            return true;
        };

        std::vector<std::pair<BlockId, ValueId>> toHoist;
        uint32_t generalHoisted = 0;
        // Fixed-point scan so hoisting LoadGuard / subexpressions enables hoisting dependent GLoad* / ops.
        for (int round = 0; round < 4; ++round) {
            bool progress = false;
            for (BlockId b : loopRpo) {
                for (ValueId v : f.blocks[b].insts) {
                    if (valBlock[v] != b) continue;  // already marked hoisted
                    if (!canHoist(b, v, generalHoisted)) continue;
                    // Hoist any loop-local Const* operands before v so SSA dominance holds in the preheader.
                    ValueId ops[3];
                    const uint32_t n = ValueOperands(f.insts[v], ops);
                    for (uint32_t i = 0; i < n; ++i) {
                        const ValueId c = ops[i];
                        if (c != kNoValue && isConstOp(c) && valBlock[c] < curNb && inLoop[valBlock[c]]) {
                            const BlockId cb = valBlock[c];
                            valBlock[c] = outsidePred;
                            toHoist.push_back({cb, c});
                        }
                    }
                    const bool isMemOrGuard = (f.insts[v].op == Op::LoadGuard) || (LoadBytes(f.insts[v].op) != 0);
                    if (!isMemOrGuard) ++generalHoisted;
                    valBlock[v] = outsidePred;  // outside loop for subsequent invariant checks
                    toHoist.push_back({b, v});
                    progress = true;
                }
            }
            if (!progress) break;
        }
        if (toHoist.empty()) continue;

        BlockId preheader = outsidePred;
        if (!canDirectPreheader) {
            // Split edge outsidePred -> lp.header with a fresh preheader block.
            preheader = static_cast<BlockId>(f.blocks.size());
            Block ph;
            ph.pc = f.blocks[lp.header].pc;
            ph.preds.push_back(outsidePred);
            const ValueId jmpId = static_cast<ValueId>(f.insts.size());
            Inst jmp;
            jmp.op = Op::Jump;
            jmp.type = Type::None;
            jmp.flags = kFlagSideEffect;
            jmp.imm = lp.header;
            f.insts.push_back(jmp);
            valBlock.push_back(preheader);
            ph.insts.push_back(jmpId);
            f.blocks.push_back(std::move(ph));

            Inst& br = f.insts[f.blocks[outsidePred].insts.back()];
            const BlockId t = static_cast<BlockId>(br.imm);
            const BlockId fl = static_cast<BlockId>(br.imm >> 32);
            if (t == lp.header)
                br.imm = static_cast<uint64_t>(preheader) | (uint64_t{fl} << 32);
            else
                br.imm = static_cast<uint64_t>(t) | (uint64_t{preheader} << 32);

            for (BlockId& p : f.blocks[lp.header].preds) {
                if (p == outsidePred) {
                    p = preheader;
                    break;
                }
            }
            for (const auto& [b, v] : toHoist) valBlock[v] = preheader;
        }

        // Remove hoisted instructions from their original blocks and insert before preheader's terminator.
        std::vector<uint8_t> hoistedMask(f.insts.size(), 0);
        for (const auto& [b, v] : toHoist) hoistedMask[v] = 1;
        for (BlockId b : loopRpo) {
            auto& insts = f.blocks[b].insts;
            size_t out = 0;
            for (ValueId v : insts)
                if (!hoistedMask[v]) insts[out++] = v;
            insts.resize(out);
        }
        auto& phInsts = f.blocks[preheader].insts;
        const ValueId phTerm = phInsts.back();
        phInsts.pop_back();
        for (const auto& [b, v] : toHoist) phInsts.push_back(v);
        phInsts.push_back(phTerm);
        changed = true;
        if (!canDirectPreheader) {
            didSplit = true;
            break;  // CFG changed: recompute dominators & loops before hoisting outer loops
        }
    }

    return changed;
}

bool HoistLoopInvariants(Function& f) {
    bool any = false;
    for (int iter = 0; iter < 6; ++iter) {
        bool didSplit = false;
        const bool c = HoistLoopInvariantsOnce(f, didSplit);
        any |= c;
        if (!didSplit) break;
    }
    return any;
}

// ---------------------------------------------------------------------------------------------------------------
// Cross-block guest memory forwarding along single-predecessor dominator chains

bool ForwardGuestMemoryCrossBlock(Function& f) {
    const uint32_t nb = static_cast<uint32_t>(f.blocks.size());
    const uint32_t nv = static_cast<uint32_t>(f.insts.size());
    if (nb < 2 || nv == 0) return false;

    auto canonLoadOp = [](Op op) -> Op {
        switch (op) {
            case Op::Load8: case Op::GLoad8: return Op::Load8;
            case Op::Load16: case Op::GLoad16: return Op::Load16;
            case Op::Load16S: case Op::GLoad16S: return Op::Load16S;
            case Op::Load32: case Op::GLoad32: return Op::Load32;
            case Op::Load64: case Op::GLoad64: return Op::Load64;
            case Op::LoadRev16: case Op::GLoadRev16: return Op::LoadRev16;
            case Op::LoadRev32: case Op::GLoadRev32: return Op::LoadRev32;
            case Op::LoadRev64: case Op::GLoadRev64: return Op::LoadRev64;
            default: return Op::Count;
        }
    };
    auto forwardLoadOpForStore = [](Op op) -> Op {
        switch (op) {
            case Op::Store32: case Op::GStore32: return Op::Load32;
            case Op::StoreRev32: case Op::GStoreRev32: return Op::LoadRev32;
            case Op::Store64: case Op::GStore64: return Op::Load64;
            case Op::StoreRev64: case Op::GStoreRev64: return Op::LoadRev64;
            default: return Op::Count;
        }
    };
    struct MemAddr {
        ValueId root = kNoValue;
        uint32_t off = 0;
        uint32_t size = 0;
        bool canonConst = false;
        bool constRam = false;
    };
    std::vector<ValueId> repl(nv);
    for (ValueId v = 0; v < nv; ++v) repl[v] = v;
    auto resolve = [&](ValueId v) -> ValueId {
        if (v == kNoValue) return kNoValue;
        while (repl[v] != v) v = repl[v];
        return v;
    };
    auto resolveMem = [&](ValueId addrVal, uint32_t extraOff, uint32_t size) -> MemAddr {
        addrVal = resolve(addrVal);
        RootOffset ro = ResolveAddr(f, addrVal);
        if (ro.root != kConstRoot) ro.root = resolve(ro.root);
        ro.off += extraOff;
        MemAddr m{ro.root, ro.off, size, false, false};
        if (ro.root == kConstRoot) {
            const uint32_t win = ro.off & layout::kWindowMask;
            const guest::Span sp = guest::SpanAt(win);
            if ((sp.ram || sp.mmio) && uint64_t{win} + size <= sp.end) {
                m.off = sp.canonical + (win - sp.start);
                m.canonConst = true;
                m.constRam = sp.ram;
            }
        }
        return m;
    };
    auto provablyDisjoint = [](const MemAddr& a, const MemAddr& b) -> bool {
        if (a.root != b.root) return false;
        if (a.canonConst && b.canonConst)
            return uint64_t{a.off} + a.size <= b.off || uint64_t{b.off} + b.size <= a.off;
        constexpr uint32_t kStride = layout::kMem1.size;  // 32 MiB MEM1 mirror stride
        const uint32_t d = (b.off - a.off) & (kStride - 1u);
        return d >= a.size && (kStride - d) >= b.size;
    };
    struct Entry {
        MemAddr addr;
        Op loadOp;
        ValueId val;
    };

    const std::vector<BlockId> rpo = ReversePostOrder(f);
    std::vector<std::vector<Entry>> outState(nb);
    bool changed = false;

    for (BlockId b : rpo) {
        std::vector<Entry> known;
        if (f.blocks[b].preds.size() == 1 && !f.blocks[b].barrierEntry) {
            const BlockId pred = f.blocks[b].preds[0];
            // Only inherit if pred didn't leave via Call / CallIndirect (which clobbers memory).
            const Op termOp = f.insts[f.blocks[pred].insts.back()].op;
            if (termOp == Op::Jump || termOp == Op::Branch) known = outState[pred];
        }
        for (ValueId v : f.blocks[b].insts) {
            const Inst& in = f.insts[v];
            if ((in.flags & kFlagBarrier) || in.op == Op::CallHelper || in.op == Op::Interp || in.op == Op::Dcbz ||
                in.op == Op::PsqStore || in.op == Op::PsqStoreK || in.op == Op::Call || in.op == Op::CallIndirect) {
                known.clear();
                continue;
            }
            const Op lop = canonLoadOp(in.op);
            if (lop != Op::Count) {
                const uint32_t sz = LoadBytes(in.op);
                MemAddr m;
                if (IsGroupedLoad(in.op)) {
                    const Inst& g = f.insts[in.a];
                    m = resolveMem(g.a, static_cast<uint32_t>(GuardLo(g)) + static_cast<uint32_t>(in.imm), sz);
                } else {
                    m = resolveMem(in.a, 0, sz);
                }
                bool hit = false;
                for (const Entry& e : known) {
                    if (e.loadOp == lop && e.addr.root == m.root && e.addr.off == m.off &&
                        e.addr.canonConst == m.canonConst) {
                        repl[v] = e.val;
                        changed = true;
                        hit = true;
                        break;
                    }
                }
                if (!hit) {
                    if (known.size() >= 64) known.erase(known.begin());
                    known.push_back(Entry{m, lop, v});
                }
                continue;
            }
            const uint32_t ssz = StoreBytes(in.op);
            if (ssz != 0) {
                MemAddr m;
                if (IsGroupedStore(in.op)) {
                    const Inst& g = f.insts[in.a];
                    m = resolveMem(g.a, static_cast<uint32_t>(GuardLo(g)) + static_cast<uint32_t>(in.imm), ssz);
                } else {
                    m = resolveMem(in.a, 0, ssz);
                }
                size_t kept = 0;
                for (size_t k = 0; k < known.size(); ++k)
                    if (provablyDisjoint(known[k].addr, m)) known[kept++] = known[k];
                known.resize(kept);
                if (m.constRam) {
                    const Op fwdOp = forwardLoadOpForStore(in.op);
                    if (fwdOp != Op::Count) {
                        if (known.size() >= 64) known.erase(known.begin());
                        known.push_back(Entry{m, fwdOp, resolve(in.b)});
                    }
                }
            }
        }
        outState[b] = std::move(known);
    }

    if (changed) ApplyMap(f, repl);
    return changed;
}

// ---------------------------------------------------------------------------------------------------------------
// Software 16/32-bit byte-swap idiom recognition (byte-lane provenance tracking)

bool FoldBswapLoads(Function& f) {
    const uint32_t nv = static_cast<uint32_t>(f.insts.size());
    if (nv == 0) return false;
    bool hasLoad = false, hasOr = false;
    for (const Block& b : f.blocks) {
        for (ValueId v : b.insts) {
            const Op op = f.insts[v].op;
            if (op == Op::Or) hasOr = true;
            else if (op == Op::Load32 || op == Op::GLoad32 || op == Op::Load16 || op == Op::GLoad16) hasLoad = true;
            if (hasLoad && hasOr) break;
        }
        if (hasLoad && hasOr) break;
    }
    if (!hasLoad || !hasOr) return false;

    enum class LaneKind : uint8_t { Unknown = 0, Zero = 1, Byte = 2 };
    struct Lane {
        LaneKind kind = LaneKind::Unknown;
        ValueId src = kNoValue;
        uint8_t idx = 0;
    };
    struct Bytes {
        Lane b[4];
        bool tracked = false;
    };

    auto zeroBytes = []() -> Bytes {
        Bytes r;
        r.tracked = true;
        for (int i = 0; i < 4; ++i) r.b[i].kind = LaneKind::Zero;
        return r;
    };

    const std::vector<BlockId> rpo = ReversePostOrder(f);
    std::vector<Bytes> info(nv);
    std::vector<BlockId> defBlock(nv, kNoBlock);
    std::vector<std::pair<ValueId, ValueId>> swaps;  // (bswapVal, srcLoadVal)

    for (BlockId b : rpo) {
        for (ValueId v : f.blocks[b].insts) {
            defBlock[v] = b;
            const Inst& in = f.insts[v];
            if (in.type != Type::I32) continue;
            if (in.op == Op::Load32 || in.op == Op::GLoad32) {
                Bytes r;
                r.tracked = true;
                for (uint8_t i = 0; i < 4; ++i) r.b[i] = {LaneKind::Byte, v, i};
                info[v] = r;
                continue;
            }
            if (in.op == Op::Load16 || in.op == Op::GLoad16) {
                Bytes r = zeroBytes();
                r.b[0] = {LaneKind::Byte, v, 0};
                r.b[1] = {LaneKind::Byte, v, 1};
                info[v] = r;
                continue;
            }
            if (in.op == Op::ConstI32 && in.imm == 0) {
                info[v] = zeroBytes();
                continue;
            }
            Bytes out;
            bool ok = false;
            if (in.op == Op::ShlI && info[in.a].tracked && (in.imm & 7u) == 0 && in.imm <= 24) {
                const int s = static_cast<int>(in.imm / 8);
                out = zeroBytes();
                for (int i = s; i < 4; ++i) out.b[i] = info[in.a].b[i - s];
                ok = true;
            } else if (in.op == Op::ShrI && info[in.a].tracked && (in.imm & 7u) == 0 && in.imm <= 24) {
                const int s = static_cast<int>(in.imm / 8);
                out = zeroBytes();
                for (int i = 0; i + s < 4; ++i) out.b[i] = info[in.a].b[i + s];
                ok = true;
            } else if (in.op == Op::RotlI && info[in.a].tracked && (in.imm & 7u) == 0) {
                const int s = static_cast<int>((in.imm / 8) & 3);
                out.tracked = true;
                for (int i = 0; i < 4; ++i) out.b[i] = info[in.a].b[(i - s + 4) & 3];
                ok = true;
            } else if (in.op == Op::And) {
                ValueId x = kNoValue;
                uint32_t mask = 0;
                if (f.insts[in.b].op == Op::ConstI32 && info[in.a].tracked) {
                    x = in.a;
                    mask = static_cast<uint32_t>(f.insts[in.b].imm);
                } else if (f.insts[in.a].op == Op::ConstI32 && info[in.b].tracked) {
                    x = in.b;
                    mask = static_cast<uint32_t>(f.insts[in.a].imm);
                }
                if (x != kNoValue) {
                    bool byteAligned = true;
                    out = info[x];
                    for (int i = 0; i < 4; ++i) {
                        const uint32_t m = (mask >> (8 * i)) & 0xFFu;
                        if (m == 0)
                            out.b[i] = {LaneKind::Zero, kNoValue, 0};
                        else if (m != 0xFFu)
                            byteAligned = false;
                    }
                    ok = byteAligned;
                }
            } else if (in.op == Op::Ubfx && info[in.a].tracked) {
                const uint32_t lsb = static_cast<uint32_t>(in.imm & 31u);
                const uint32_t width = static_cast<uint32_t>((in.imm >> 8) & 63u);
                if ((lsb & 7u) == 0 && (width & 7u) == 0 && lsb + width <= 32) {
                    const int s = static_cast<int>(lsb / 8);
                    const int w = static_cast<int>(width / 8);
                    out = zeroBytes();
                    for (int i = 0; i < w; ++i) out.b[i] = info[in.a].b[s + i];
                    ok = true;
                }
            } else if (in.op == Op::Bfi && info[in.a].tracked && info[in.b].tracked) {
                const uint32_t lsb = static_cast<uint32_t>(in.imm & 31u);
                const uint32_t width = static_cast<uint32_t>((in.imm >> 8) & 63u);
                if ((lsb & 7u) == 0 && (width & 7u) == 0 && lsb + width <= 32) {
                    const int s = static_cast<int>(lsb / 8);
                    const int w = static_cast<int>(width / 8);
                    out = info[in.a];
                    for (int i = 0; i < w; ++i) out.b[s + i] = info[in.b].b[i];
                    ok = true;
                }
            } else if ((in.op == Op::Or || in.op == Op::Xor) && info[in.a].tracked && info[in.b].tracked) {
                out.tracked = true;
                ok = true;
                for (int i = 0; i < 4; ++i) {
                    const Lane& la = info[in.a].b[i];
                    const Lane& lb = info[in.b].b[i];
                    if (la.kind == LaneKind::Zero)
                        out.b[i] = lb;
                    else if (lb.kind == LaneKind::Zero)
                        out.b[i] = la;
                    else
                        ok = false;
                }
            }
            if (!ok) continue;
            info[v] = out;

            // Check for full 32-bit byte-swap of a single Load32/GLoad32.
            if (out.b[0].kind == LaneKind::Byte && out.b[1].kind == LaneKind::Byte &&
                out.b[2].kind == LaneKind::Byte && out.b[3].kind == LaneKind::Byte) {
                const ValueId src = out.b[0].src;
                if (out.b[1].src == src && out.b[2].src == src && out.b[3].src == src &&
                    out.b[0].idx == 3 && out.b[1].idx == 2 && out.b[2].idx == 1 && out.b[3].idx == 0) {
                    const Op sop = f.insts[src].op;
                    if (sop == Op::Load32 || sop == Op::GLoad32) swaps.push_back({v, src});
                }
            }
            // Check for 16-bit byte-swap of a single Load16/GLoad16.
            if (out.b[0].kind == LaneKind::Byte && out.b[1].kind == LaneKind::Byte &&
                out.b[2].kind == LaneKind::Zero && out.b[3].kind == LaneKind::Zero) {
                const ValueId src = out.b[0].src;
                if (out.b[1].src == src && out.b[0].idx == 1 && out.b[1].idx == 0) {
                    const Op sop = f.insts[src].op;
                    if (sop == Op::Load16 || sop == Op::GLoad16) swaps.push_back({v, src});
                }
            }
        }
    }

    if (swaps.empty()) return false;

    // Emit one LoadRev* right next to each source load and map the swapped value to it.
    std::unordered_map<ValueId, ValueId> revForSrc;
    std::vector<ValueId> repl(nv);
    for (ValueId v = 0; v < nv; ++v) repl[v] = v;

    for (const auto& [swapVal, src] : swaps) {
        ValueId revId = kNoValue;
        auto it = revForSrc.find(src);
        if (it != revForSrc.end()) {
            revId = it->second;
        } else {
            Inst rev = f.insts[src];
            switch (rev.op) {
                case Op::Load32: rev.op = Op::LoadRev32; break;
                case Op::GLoad32: rev.op = Op::GLoadRev32; break;
                case Op::Load16: rev.op = Op::LoadRev16; break;
                case Op::GLoad16: rev.op = Op::GLoadRev16; break;
                default: continue;
            }
            revId = static_cast<ValueId>(f.insts.size());
            f.insts.push_back(rev);
            repl.push_back(revId);
            auto& insts = f.blocks[defBlock[src]].insts;
            auto pos = std::find(insts.begin(), insts.end(), src);
            if (pos != insts.end()) insts.insert(pos + 1, revId);
            revForSrc[src] = revId;
        }
        repl[swapVal] = revId;
    }

    ApplyMap(f, repl);
    return true;
}

// ---------------------------------------------------------------------------------------------------------------
// Interprocedural dead-on-call StoreReg elimination

uint32_t EliminateDeadCallStores(Function& f, ReadGuestWordFn readWord, void* readUser, IsHookedPcFn isHooked,
                                 void* hookUser) noexcept {
    if (!readWord) return 0;

    struct CalleeKills {
        uint32_t gprMask = 0;  // GPRs unconditionally written before read
        uint32_t fprMask = 0;  // full-pair FPRs unconditionally written before read
        uint8_t crMask = 0;    // CR fields 0..7 unconditionally written before read
        bool ctr = false;
        uint32_t gprEnd[32] = {};
        uint32_t fprEnd[32] = {};
        uint32_t crEnd[8] = {};
        uint32_t ctrEnd = 0;
    };

    std::unordered_map<uint32_t, CalleeKills> cache;
    const auto analyze = [&](uint32_t target) -> const CalleeKills& {
        auto it = cache.find(target);
        if (it != cache.end()) return it->second;
        CalleeKills k;
        if (!guest::IsFetchable(target) || (target & 3u) != 0) return cache.emplace(target, k).first->second;
        uint32_t readGpr = 0, readFpr = 0;
        bool readCtr = false;
        constexpr uint64_t kStopMask = isa::kOpBranch | isa::kOpEndsRegion | isa::kOpTrap | isa::kOpMultiple |
                                       isa::kOpPrivileged | isa::kOpMsr | isa::kOpReadsCr | isa::kOpWritesCrBit |
                                       isa::kOpWritesCrAll | isa::kOpInvalidate | isa::kOpZeroLine | isa::kOpReadsXer |
                                       isa::kOpWritesXer | isa::kOpReservation | isa::kOpWritesFpscr;
        for (uint32_t step = 0; step < 16; ++step) {
            const uint32_t pc = target + step * 4u;
            if (!guest::IsFetchable(pc)) break;
            if (isHooked && isHooked(hookUser, pc)) break;
            uint32_t w = 0;
            if (!readWord(readUser, pc, &w)) break;
            const isa::Opcode op = isa::Decode(w);
            if (op == isa::Opcode::Invalid) break;
            const uint64_t fl = isa::Info(op).flags;
            if (fl & kStopMask) break;
            if (fl & isa::kOpSpr) {
                if (op != isa::Opcode::Mfspr && op != isa::Opcode::Mtspr) break;
                const uint32_t spr = isa::Spr(w);
                if (spr != 8u && spr != 9u) break;  // only LR (8) and CTR (9)
            }
            // Reads first.
            if (fl & isa::kOpInA) readGpr |= 1u << isa::Ra(w);
            if ((fl & isa::kOpInA0) && isa::Ra(w) != 0) readGpr |= 1u << isa::Ra(w);
            if (fl & isa::kOpInB) readGpr |= 1u << isa::Rb(w);
            if (fl & isa::kOpInS) readGpr |= 1u << isa::Rs(w);
            if (op == isa::Opcode::Rlwimi) readGpr |= 1u << isa::Ra(w);
            if (fl & isa::kOpInFA) readFpr |= 1u << isa::Fra(w);
            if (fl & isa::kOpInFB) readFpr |= 1u << isa::Frb(w);
            if (fl & isa::kOpInFC) readFpr |= 1u << isa::Frc(w);
            if (fl & isa::kOpInFS) readFpr |= 1u << isa::Frs(w);
            if (op == isa::Opcode::Mfspr && isa::Spr(w) == 9u) readCtr = true;
            // Unconditional writes of registers not yet read.
            const uint32_t endPc = pc + 4u;
            auto killGpr = [&](uint32_t r) {
                if (!(readGpr & (1u << r)) && !(k.gprMask & (1u << r))) {
                    k.gprMask |= 1u << r;
                    k.gprEnd[r] = endPc;
                }
            };
            auto killFpr = [&](uint32_t fr) {
                if (!(readFpr & (1u << fr)) && !(k.fprMask & (1u << fr))) {
                    k.fprMask |= 1u << fr;
                    k.fprEnd[fr] = endPc;
                }
            };
            auto killCr = [&](uint32_t c) {
                if (!(k.crMask & (1u << c))) {
                    k.crMask |= static_cast<uint8_t>(1u << c);
                    k.crEnd[c] = endPc;
                }
            };
            if (fl & isa::kOpOutD) killGpr(isa::Rd(w));
            if (fl & isa::kOpOutA) killGpr(isa::Ra(w));
            if ((fl & isa::kOpOutFD) && !(fl & isa::kOpKeepsPs1)) killFpr(isa::Frd(w));
            if (fl & isa::kOpSetsCr0) killCr(0);
            if ((fl & isa::kOpRc) && isa::Rc(w)) killCr((fl & isa::kOpFloat) ? 1u : 0u);
            if (fl & isa::kOpWritesCrf) killCr(isa::CrfD(w));
            if (op == isa::Opcode::Mtspr && isa::Spr(w) == 9u && !readCtr && !k.ctr) {
                k.ctr = true;
                k.ctrEnd = endPc;
            }
        }
        return cache.emplace(target, k).first->second;
    };

    uint32_t eliminated = 0;
    for (Block& blk : f.blocks) {
        if (blk.insts.size() < 2) continue;
        const Inst& term = f.insts[blk.insts.back()];
        if (term.op != Op::Call && term.op != Op::Exit) continue;
        const uint32_t target = static_cast<uint32_t>(term.imm);
        const CalleeKills& kills = analyze(target);
        if (kills.gprMask == 0 && kills.fprMask == 0 && kills.crMask == 0 && !kills.ctr) continue;

        uint32_t maxEnd = 0;
        std::vector<bool> drop(blk.insts.size(), false);
        bool anyDrop = false;
        for (size_t i = blk.insts.size() - 1; i-- > 0;) {
            const ValueId v = blk.insts[i];
            const Inst& in = f.insts[v];
            if (in.op == Op::StoreReg) {
                const Reg reg = static_cast<Reg>(in.imm);
                // Never drop GQR or SDA stores (they emit runtime specialization guards).
                if (reg == GprReg(2) || reg == GprReg(13)) continue;
                const uint32_t gn = static_cast<uint32_t>(reg) - static_cast<uint32_t>(Reg::Gqr0);
                if (gn < 8u) continue;
                uint32_t needEnd = 0;
                const uint32_t gprIdx = static_cast<uint32_t>(reg) - static_cast<uint32_t>(GprReg(0));
                const uint32_t fprIdx = static_cast<uint32_t>(reg) - static_cast<uint32_t>(FprReg(0));
                const uint32_t crIdx = static_cast<uint32_t>(reg) - static_cast<uint32_t>(CrReg(0));
                if (gprIdx < 32u && (kills.gprMask & (1u << gprIdx))) {
                    needEnd = kills.gprEnd[gprIdx];
                } else if (fprIdx < 32u && (kills.fprMask & (1u << fprIdx))) {
                    needEnd = kills.fprEnd[fprIdx];
                } else if (crIdx < 8u && (kills.crMask & (1u << crIdx))) {
                    needEnd = kills.crEnd[crIdx];
                } else if (reg == Reg::Ctr && kills.ctr) {
                    needEnd = kills.ctrEnd;
                }
                if (needEnd != 0) {
                    drop[i] = true;
                    anyDrop = true;
                    if (needEnd > maxEnd) maxEnd = needEnd;
                    ++eliminated;
                }
                continue;
            }
            // Stop at any instruction that might read State or have side effects.
            if (in.op == Op::LoadReg || (in.flags & (kFlagSideEffect | kFlagBarrier)) ||
                (GetOpInfo(in.op).flags & kOpSideEffect))
                break;
        }
        if (anyDrop) {
            size_t w = 0;
            for (size_t i = 0; i < blk.insts.size(); ++i)
                if (!drop[i]) blk.insts[w++] = blk.insts[i];
            blk.insts.resize(w);
        }
        if (maxEnd > target) MergeCodeRange(f.code, target, maxEnd);
    }
    return eliminated;
}

// ---------------------------------------------------------------------------------------------------------------
// Tier 2 pipeline driver

void RunTier2Passes(Function& f, bool specialized) {
    // Clean up constants, lanes, and dead values only when GQR / SDA specialization or dead-call-store removal changed f.
    if (specialized) {
        bool c = false;
        c |= FoldConstants(f);
        c |= SimplifyLanes(f);
        c |= RemoveUnreachableBlocks(f);
        c |= CleanupPhis(f);
        c |= ForwardRegLoads(f);
        c |= EliminateDeadStores(f);
        c |= EliminateCleanValues(f);
        c |= EliminateDeadCode(f);
        if (c) {
            bool c2 = false;
            c2 |= FoldConstants(f);
            c2 |= SimplifyLanes(f);
            c2 |= CleanupPhis(f);
            c2 |= EliminateDeadStores(f);
            if (c2) EliminateDeadCode(f);
        }
    }
    // Software byte-swap recognition on Load* / GLoad* (e.g. LZ77 decompressor 0x80206018).
    if (FoldBswapLoads(f)) EliminateDeadCode(f);
    // Re-run endian-neutral, memory forwarding, coalescing, and pairing after SDA/GQR specialization.
    if (specialized) {
        if (OptimizeEndianNeutral(f)) EliminateDeadCode(f);
        if (ForwardGuestMemory(f)) EliminateDeadCode(f);
    }
    if (CoalesceStores(f, 3)) EliminateDeadCode(f);
    if (CoalesceLoads(f, 2)) EliminateDeadCode(f);
    if (specialized) {
        if (PairMemoryOps(f)) EliminateDeadCode(f);
    }
    FuseCompareBranches(f);
}

}  // namespace poyopc::ir
