#include "ir/analysis.h"

#include <algorithm>

namespace poyopc::ir {

std::vector<BlockId> ReversePostOrder(const Function& f) {
    const uint32_t n = static_cast<uint32_t>(f.blocks.size());
    std::vector<BlockId> post;
    if (n == 0) return post;
    post.reserve(n);
    std::vector<uint8_t> state(n, 0);  // 0 unvisited, 1 on stack, 2 done
    struct Frame {
        BlockId b;
        uint32_t next;
        uint32_t count;
        BlockId succ[2];
    };
    std::vector<Frame> stack;
    auto push = [&](BlockId b) {
        Frame fr{b, 0, 0, {kNoBlock, kNoBlock}};
        fr.count = Successors(f, b, fr.succ);
        state[b] = 1;
        stack.push_back(fr);
    };
    push(0);
    while (!stack.empty()) {
        Frame& top = stack.back();
        if (top.next < top.count) {
            const BlockId s = top.succ[top.next++];
            if (s < n && state[s] == 0) push(s);
            continue;
        }
        state[top.b] = 2;
        post.push_back(top.b);
        stack.pop_back();
    }
    return std::vector<BlockId>(post.rbegin(), post.rend());
}

std::vector<BlockId> ComputeBlockOrder(const Function& f) {
    const uint32_t n = static_cast<uint32_t>(f.blocks.size());
    if (n <= 2) return ReversePostOrder(f);
    const Dominators dom = ComputeDominators(f);
    // Compute natural loop nesting depth for each block via backedges (u -> h where h dominates u).
    std::vector<uint16_t> loopDepth(n, 0);
    std::vector<uint8_t> inLoop(n, 0);
    std::vector<BlockId> work;
    for (BlockId u = 0; u < n; ++u) {
        if (!dom.Reachable(u)) continue;
        BlockId succ[2];
        const uint32_t ns = Successors(f, u, succ);
        for (uint32_t k = 0; k < ns; ++k) {
            const BlockId h = succ[k];
            if (h >= n || !dom.Dominates(h, u)) continue;
            work.clear();
            inLoop[h] = 1;
            ++loopDepth[h];
            if (u != h && !inLoop[u]) {
                inLoop[u] = 1;
                ++loopDepth[u];
                work.push_back(u);
            }
            while (!work.empty()) {
                const BlockId x = work.back();
                work.pop_back();
                for (BlockId p : f.blocks[x].preds) {
                    if (p < n && dom.Reachable(p) && !inLoop[p]) {
                        inLoop[p] = 1;
                        ++loopDepth[p];
                        work.push_back(p);
                    }
                }
            }
            // Clear only touched markers (loop headers are few).
            std::fill(inLoop.begin(), inLoop.end(), 0);
        }
    }
    // Cold exit score: blocks outside loops ending in HostExit / Exit / ExitIndirect / Return go later in layout.
    auto priority = [&](BlockId b) -> int {
        const Op top = f.insts[f.blocks[b].insts.back()].op;
        int score = static_cast<int>(loopDepth[b]) * 4;
        if (loopDepth[b] == 0) {
            if (top == Op::HostExit) score -= 3;
            else if (top == Op::Exit || top == Op::ExitIndirect || top == Op::Return) score -= 2;
        }
        return score;
    };
    std::vector<BlockId> post;
    post.reserve(n);
    std::vector<uint8_t> state(n, 0);
    struct Frame {
        BlockId b;
        uint32_t next;
        uint32_t count;
        BlockId succ[2];
    };
    std::vector<Frame> stack;
    auto push = [&](BlockId b) {
        Frame fr{b, 0, 0, {kNoBlock, kNoBlock}};
        fr.count = Successors(f, b, fr.succ);
        // In reversed postorder, the successor explored LAST lands immediately after `b`.
        // Explore lower-priority (cold / loop-exit) successor FIRST so hotter / in-loop successor falls through!
        if (fr.count == 2 && priority(fr.succ[0]) > priority(fr.succ[1])) std::swap(fr.succ[0], fr.succ[1]);
        state[b] = 1;
        stack.push_back(fr);
    };
    push(0);
    while (!stack.empty()) {
        Frame& top = stack.back();
        if (top.next < top.count) {
            const BlockId s = top.succ[top.next++];
            if (s < n && state[s] == 0) push(s);
            continue;
        }
        state[top.b] = 2;
        post.push_back(top.b);
        stack.pop_back();
    }
    return std::vector<BlockId>(post.rbegin(), post.rend());
}

bool Dominators::Dominates(BlockId a, BlockId b) const {
    if (!Reachable(a) || !Reachable(b)) return false;
    while (true) {
        if (a == b) return true;
        if (b == 0) return false;
        // Walking up from b only meets blocks earlier in RPO; stop once past a.
        if (rpoIndex[b] < rpoIndex[a]) return false;
        b = idom[b];
    }
}

Dominators ComputeDominators(const Function& f) {
    const uint32_t n = static_cast<uint32_t>(f.blocks.size());
    Dominators d;
    d.idom.assign(n, kNoBlock);
    d.rpoIndex.assign(n, ~0u);
    if (n == 0) return d;
    const std::vector<BlockId> rpo = ReversePostOrder(f);
    for (uint32_t i = 0; i < rpo.size(); ++i) d.rpoIndex[rpo[i]] = i;
    d.idom[0] = 0;
    auto intersect = [&](BlockId a, BlockId b) {
        while (a != b) {
            while (d.rpoIndex[a] > d.rpoIndex[b]) a = d.idom[a];
            while (d.rpoIndex[b] > d.rpoIndex[a]) b = d.idom[b];
        }
        return a;
    };
    bool changed = true;
    while (changed) {
        changed = false;
        for (uint32_t i = 1; i < rpo.size(); ++i) {
            const BlockId b = rpo[i];
            BlockId newIdom = kNoBlock;
            for (BlockId p : f.blocks[b].preds) {
                if (p >= n || d.rpoIndex[p] == ~0u || d.idom[p] == kNoBlock) continue;
                newIdom = newIdom == kNoBlock ? p : intersect(p, newIdom);
            }
            if (newIdom != kNoBlock && d.idom[b] != newIdom) {
                d.idom[b] = newIdom;
                changed = true;
            }
        }
    }
    return d;
}

Placement ComputePlacement(const Function& f) {
    Placement p;
    p.block.assign(f.insts.size(), kNoBlock);
    p.index.assign(f.insts.size(), ~0u);
    for (BlockId b = 0; b < f.blocks.size(); ++b) {
        const auto& insts = f.blocks[b].insts;
        for (uint32_t i = 0; i < insts.size(); ++i) {
            if (insts[i] >= f.insts.size()) continue;
            p.block[insts[i]] = b;
            p.index[insts[i]] = i;
        }
    }
    return p;
}

std::vector<uint32_t> UseCounts(const Function& f) {
    std::vector<uint32_t> counts(f.insts.size(), 0);
    for (const Block& block : f.blocks)
        for (ValueId v : block.insts)
            ForEachUse(f, v, [&](ValueId u) {
                if (u < counts.size()) ++counts[u];
            });
    return counts;
}

uint32_t PredIndex(const Function& f, BlockId b, BlockId pred) {
    const auto& preds = f.blocks[b].preds;
    for (uint32_t i = 0; i < preds.size(); ++i)
        if (preds[i] == pred) return i;
    return ~0u;
}

bool BitSet::Any() const {
    for (uint64_t w : words)
        if (w) return true;
    return false;
}

Liveness ComputeLiveness(const Function& f, OperandsFn operands, const void* ctx,
                         const std::vector<uint8_t>* ignore) {
    const uint32_t nb = static_cast<uint32_t>(f.blocks.size());
    const uint32_t nv = static_cast<uint32_t>(f.insts.size());
    Liveness live;
    live.liveIn.resize(nb);
    live.liveOut.resize(nb);
    std::vector<BitSet> use(nb), def(nb);
    for (BlockId b = 0; b < nb; ++b) {
        live.liveIn[b].Resize(nv);
        live.liveOut[b].Resize(nv);
        use[b].Resize(nv);
        def[b].Resize(nv);
    }
    const std::vector<BlockId> rpo = ReversePostOrder(f);
    std::vector<uint8_t> reachable(nb, 0);
    for (BlockId b : rpo) reachable[b] = 1;

    for (BlockId b : rpo) {
        for (ValueId v : f.blocks[b].insts) {
            const Inst& inst = f.insts[v];
            if (inst.op != Op::Phi && !(ignore && (*ignore)[v])) {
                ValueId ops[3];
                const uint32_t n = operands ? operands(f, v, ops, ctx) : ValueOperands(inst, ops);
                for (uint32_t i = 0; i < n; ++i)
                    if (ops[i] < nv && !def[b].Test(ops[i])) use[b].Set(ops[i]);
            }
            def[b].Set(v);
        }
    }
    // Phi arguments flowing out of each predecessor: added to liveOut directly (they are not live into the Phi's
    // block).
    std::vector<BitSet> phiOut(nb);
    for (BlockId b = 0; b < nb; ++b) phiOut[b].Resize(nv);
    for (BlockId b : rpo) {
        const Block& block = f.blocks[b];
        for (ValueId v : block.insts) {
            const Inst& inst = f.insts[v];
            if (inst.op != Op::Phi) break;
            if (ignore && (*ignore)[v]) continue;
            for (uint32_t k = 0; k < inst.a && k < block.preds.size(); ++k) {
                const BlockId p = block.preds[k];
                const ValueId arg = f.phiArgs[inst.imm + k];
                if (p < nb && reachable[p] && arg < nv) phiOut[p].Set(arg);
            }
        }
    }
    const uint32_t words = static_cast<uint32_t>((nv + 63) / 64);
    bool changed = true;
    while (changed) {
        changed = false;
        for (uint32_t i = static_cast<uint32_t>(rpo.size()); i-- > 0;) {
            const BlockId b = rpo[i];
            BlockId succ[2];
            const uint32_t ns = Successors(f, b, succ);
            BitSet& out = live.liveOut[b];
            for (uint32_t w = 0; w < words; ++w) {
                uint64_t o = phiOut[b].words[w];
                for (uint32_t s = 0; s < ns; ++s)
                    if (succ[s] < nb) o |= live.liveIn[succ[s]].words[w];
                out.words[w] = o;
                const uint64_t in = use[b].words[w] | (o & ~def[b].words[w]);
                if (in != live.liveIn[b].words[w]) {
                    live.liveIn[b].words[w] = in;
                    changed = true;
                }
            }
        }
    }
    return live;
}

// --- State values

void StateTransfer(const Function& f, ValueId v, ValueId* sv) {
    const Inst& inst = f.insts[v];
    if (inst.flags & kFlagBarrier) {
        for (uint32_t r = 0; r < kRegCount; ++r) sv[r] = kNoValue;
        return;
    }
    if (inst.op == Op::LoadReg) {
        sv[inst.imm] = v;
    } else if (inst.op == Op::StoreReg) {
        ValueId& k = sv[inst.imm];
        if (k != inst.a) k = RegStateSize(static_cast<Reg>(inst.imm)) == 1 ? kNoValue : inst.a;
    }
}

namespace {

constexpr ValueId kSvTop = ~1u;  // optimistic "not reached yet" (only while solving)

// Per block and register: what the block does to State's copy of the register, as seen from its end.
enum : ValueId { kSvPass = ~2u };  // the block leaves it as it found it (otherwise: a value, or kNoValue)

}  // namespace

StateValues ComputeStateValues(const Function& f) {
    const uint32_t nb = static_cast<uint32_t>(f.blocks.size());
    StateValues sv;
    sv.in.assign(static_cast<size_t>(nb) * kRegCount, kNoValue);
    if (nb == 0) return sv;
    const std::vector<BlockId> rpo = ReversePostOrder(f);
    std::vector<uint8_t> reachable(nb, 0);
    for (BlockId b : rpo) reachable[b] = 1;

    // Block summaries. Registers no LoadReg / StoreReg names are unknown everywhere (only those two make a value
    // known), so the solver below only works on the registers the function touches.
    std::vector<ValueId> gen(static_cast<size_t>(nb) * kRegCount, kSvPass);
    bool touchedReg[kRegCount] = {};
    for (BlockId b : rpo) {
        ValueId* g = &gen[static_cast<size_t>(b) * kRegCount];
        for (ValueId v : f.blocks[b].insts) {
            const Inst& inst = f.insts[v];
            if (inst.flags & kFlagBarrier) {
                for (uint32_t r = 0; r < kRegCount; ++r) g[r] = kNoValue;
            } else if (inst.op == Op::LoadReg) {
                g[inst.imm] = v;
                touchedReg[inst.imm] = true;
            } else if (inst.op == Op::StoreReg) {
                touchedReg[inst.imm] = true;
                ValueId& k = g[inst.imm];
                // A 1-byte register keeps a known value only if it is stored again; from a pass-through state the
                // stored value's width is unknown here, so be conservative.
                if (k != inst.a) k = RegStateSize(static_cast<Reg>(inst.imm)) == 1 ? kNoValue : inst.a;
            }
        }
    }
    auto out = [&](BlockId p, uint32_t r) {
        const ValueId g = gen[static_cast<size_t>(p) * kRegCount + r];
        return g == kSvPass ? sv.in[static_cast<size_t>(p) * kRegCount + r] : g;
    };
    uint32_t regs[kRegCount];
    uint32_t nregs = 0;
    for (uint32_t r = 0; r < kRegCount; ++r)
        if (touchedReg[r]) regs[nregs++] = r;
    // Initial claims: Top (optimistic) for every reachable block that can be entered from a predecessor.
    for (BlockId b : rpo)
        if (b != 0 && !f.blocks[b].barrierEntry)
            for (uint32_t i = 0; i < nregs; ++i) sv.in[static_cast<size_t>(b) * kRegCount + regs[i]] = kSvTop;

    // The block of each phi (PlacedIn in O(1)), and per block and predecessor index the phis sorted by their argument
    // for that predecessor (then by position), so meet finds the phi matching a register's incoming values by a
    // binary search instead of trying every phi of the block for every register.
    const uint32_t nv = static_cast<uint32_t>(f.insts.size());
    std::vector<BlockId> phiBlock(nv, kNoBlock);
    struct ArgPhi {
        ValueId arg;
        uint32_t index;  // the phi's position among its block's phis
        ValueId phi;
        bool operator<(const ArgPhi& o) const { return arg != o.arg ? arg < o.arg : index < o.index; }
    };
    std::vector<uint32_t> byArgFirst(nb + 1, 0);  // per block: the start of its (pred index, phis) table
    std::vector<ArgPhi> byArg;
    byArg.reserve(f.phiArgs.size());
    for (BlockId b = 0; b < nb; ++b) {
        byArgFirst[b] = static_cast<uint32_t>(byArg.size());
        if (!reachable[b]) continue;
        const Block& block = f.blocks[b];
        uint32_t nphi = 0;
        for (ValueId v : block.insts) {
            if (f.insts[v].op != Op::Phi) break;
            phiBlock[v] = b;
            ++nphi;
        }
        if (nphi == 0) continue;
        const uint32_t np = static_cast<uint32_t>(block.preds.size());
        for (uint32_t k = 0; k < np; ++k) {
            const size_t first = byArg.size();
            for (uint32_t i = 0; i < nphi; ++i) {
                const Inst& phi = f.insts[block.insts[i]];
                // A phi without an argument for k is tried for every k0 >= its argument count (kNoValue sorts last).
                byArg.push_back(ArgPhi{k < phi.a ? f.phiArgs[phi.imm + k] : kNoValue, i, block.insts[i]});
            }
            std::sort(byArg.begin() + static_cast<ptrdiff_t>(first), byArg.end());
        }
    }
    byArgFirst[nb] = static_cast<uint32_t>(byArg.size());
    auto PlacedIn = [&](BlockId b, ValueId w) { return w < nv && phiBlock[w] == b; };
    // The value a block start can claim for register r from its predecessors' ends (Top preds skipped).
    auto meet = [&](BlockId b, uint32_t r) -> ValueId {
        const Block& block = f.blocks[b];
        ValueId common = kSvTop;
        bool same = true;
        for (BlockId p : block.preds) {
            if (!reachable[p]) continue;
            const ValueId o = out(p, r);
            if (o == kSvTop) continue;
            if (o == kNoValue) return kNoValue;
            if (common == kSvTop) common = o;
            else if (common != o) same = false;
        }
        if (common == kSvTop) return common;
        if (same && !(f.insts[common].op == Op::Phi && PlacedIn(b, common))) return common;
        // The first phi (in block order) whose argument for every reachable, non-Top predecessor is that
        // predecessor's value. It must match at the first such predecessor k0, so only the phis with that argument
        // there (and those without an argument k0) are tried, in block order.
        const uint32_t np = static_cast<uint32_t>(block.preds.size());
        uint32_t k0 = 0;
        ValueId o0 = kSvTop;
        for (; k0 < np; ++k0) {
            const BlockId p = block.preds[k0];
            if (!reachable[p]) continue;
            o0 = out(p, r);
            if (o0 != kSvTop) break;
        }
        const uint32_t nphi = np ? (byArgFirst[b + 1] - byArgFirst[b]) / np : 0;
        if (nphi == 0 || k0 == np) return kNoValue;
        const ArgPhi* table = byArg.data() + byArgFirst[b] + static_cast<size_t>(k0) * nphi;
        auto matches = [&](ValueId v) {
            const Inst& phi = f.insts[v];
            for (uint32_t k = 0; k < np && k < phi.a; ++k) {
                const BlockId p = block.preds[k];
                if (!reachable[p]) continue;
                const ValueId o = out(p, r);
                if (o != kSvTop && o != f.phiArgs[phi.imm + k]) return false;
            }
            return true;
        };
        const ArgPhi* lo = std::lower_bound(table, table + nphi, ArgPhi{o0, 0, 0});
        ValueId best = kNoValue;
        uint32_t bestIndex = ~0u;
        for (const ArgPhi* it = lo; it != table + nphi && it->arg == o0; ++it)
            if (matches(it->phi)) {
                best = it->phi;
                bestIndex = it->index;
                break;
            }
        // Phis with no argument k0 (only in malformed input) sort last.
        for (const ArgPhi* it = std::lower_bound(table, table + nphi, ArgPhi{kNoValue, 0, 0});
             it != table + nphi && it->index < bestIndex; ++it)
            if (matches(it->phi)) {
                best = it->phi;
                break;
            }
        return best;
    };
    // Sweeps in RPO over the blocks whose predecessors changed since they were last met (all of them at first).
    std::vector<uint8_t> dirty(nb, 1);
    auto touchSuccessors = [&](BlockId b) {
        BlockId succ[2];
        const uint32_t ns = Successors(f, b, succ);
        for (uint32_t si = 0; si < ns; ++si) dirty[succ[si]] = 1;
    };
    for (int round = 0; round < 16; ++round) {
        bool changed = false;
        for (BlockId b : rpo) {
            if (b == 0 || f.blocks[b].barrierEntry || !dirty[b]) continue;
            dirty[b] = 0;
            ValueId* in = sv.InRow(b);
            bool rowChanged = false;
            for (uint32_t i = 0; i < nregs; ++i) {
                const uint32_t r = regs[i];
                const ValueId m = meet(b, r);
                if (m != in[r]) {
                    in[r] = m;
                    rowChanged = true;
                }
            }
            if (rowChanged) {
                changed = true;
                touchSuccessors(b);
            }
        }
        if (!changed) break;
    }
    // Check every claim against the local rules; drop failures until all hold (each step only drops, so this ends).
    auto holds = [&](BlockId b, uint32_t r, ValueId w) {
        const Block& block = f.blocks[b];
        const bool isPhi = f.insts[w].op == Op::Phi && PlacedIn(b, w);  // one of b's own phis
        for (uint32_t k = 0; k < block.preds.size(); ++k) {
            const BlockId p = block.preds[k];
            if (!reachable[p]) continue;
            const ValueId o = out(p, r);
            if (o == kNoValue || o == kSvTop) return false;
            // A phi of b is reassigned on every edge into b: State must hold its argument for that edge (holding
            // the phi's previous value is not enough on a back edge).
            if (isPhi ? (k >= f.insts[w].a || f.phiArgs[f.insts[w].imm + k] != o) : o != w) return false;
        }
        return true;
    };
    for (BlockId b : rpo) {
        ValueId* in = sv.InRow(b);
        for (uint32_t i = 0; i < nregs; ++i)
            if (in[regs[i]] == kSvTop) in[regs[i]] = kNoValue;
    }
    std::fill(dirty.begin(), dirty.end(), 1);
    for (bool changed = true; changed;) {
        changed = false;
        for (BlockId b : rpo) {
            if (b == 0 || f.blocks[b].barrierEntry || !dirty[b]) continue;
            dirty[b] = 0;
            ValueId* in = sv.InRow(b);
            bool rowChanged = false;
            for (uint32_t i = 0; i < nregs; ++i) {
                const uint32_t r = regs[i];
                if (in[r] == kNoValue || holds(b, r, in[r])) continue;
                in[r] = kNoValue;
                rowChanged = true;
            }
            if (rowChanged) {
                changed = true;
                touchSuccessors(b);
            }
        }
    }
    return sv;
}

}  // namespace poyopc::ir
