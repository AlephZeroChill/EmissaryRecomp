#include "frontend_test_util.h"

#include "interp/interp.h"
#include "ir/ir_interp.h"
#include "ir/passes.h"
#include "ir/print.h"
#include "ir/verify.h"
#include "isa/cr.h"
#include "isa/fpenv.h"

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if !defined(_WIN32)
#include <sys/mman.h>
#endif

namespace fe_test {

using namespace poyopc;
using namespace poyopc::ir;

uint64_t EnvCount(const char* name, uint64_t fallback) {
    const char* s = std::getenv(name);
    return s && *s ? std::strtoull(s, nullptr, 0) : fallback;
}

namespace {
uint64_t Bits(std::initializer_list<uint8_t> ids) {
    uint64_t m = 0;
    for (uint8_t i : ids) m |= uint64_t{1} << i;
    return m;
}
}  // namespace

// The integer ops both backends let reuse a dying first operand's register (regalloc.h tiedOps).
void SetTiedIntOps(TargetRegs& t) {
    for (Op op : {Op::Add, Op::Sub, Op::And, Op::Or, Op::Xor, Op::Mul, Op::Nand, Op::Nor, Op::Eqv, Op::Shl, Op::Shr,
                  Op::Sar, Op::ShlI, Op::ShrI, Op::SarI, Op::RotlI, Op::Rotl, Op::Neg, Op::Not, Op::Extsb, Op::Extsh,
                  Op::Cntlz, Op::MulHS, Op::MulHU})
        t.tiedOps[static_cast<size_t>(op)] = true;
}

// x86-64 SysV-like: rsp, rbx (context), r15 (memory base), rax / rcx (scratch) pinned; xmm0 / xmm1 scratch.
TargetRegs X64Regs() {
    TargetRegs t;
    t.intRegs = {5, 12, 13, 14, 2, 6, 7, 8, 9, 10, 11};
    t.intCallerSaved = Bits({0, 1, 2, 6, 7, 8, 9, 10, 11});
    for (uint8_t i = 2; i < 16; ++i) t.vecRegs.push_back(i);
    t.vecCallerSaved = 0xFFFF;
    t.spillBytes = kSpillBytes;
    SetTiedIntOps(t);
    return t;
}

// AArch64-like: x16 / x17 scratch, x18 platform, x25-x28 pinned, x29 / x30 / sp. v8-v15 keep only 64 bits across
// calls: caller-saved for V128 values.
TargetRegs A64Regs() {
    TargetRegs t;
    for (uint8_t i = 19; i <= 24; ++i) t.intRegs.push_back(i);
    for (uint8_t i = 0; i <= 15; ++i) t.intRegs.push_back(i);
    t.intCallerSaved = 0x3FFFF;
    for (uint8_t i = 0; i < 30; ++i) t.vecRegs.push_back(i);
    t.vecCallerSaved = 0xFFFFFFFFull;
    t.spillBytes = kSpillBytes;
    SetTiedIntOps(t);
    return t;
}

namespace enc {
using isa::Encode;
uint32_t D(Opcode op, uint32_t rd, uint32_t ra, int32_t simm) {
    return Encode(op) | (rd << 21) | (ra << 16) | (static_cast<uint32_t>(simm) & 0xFFFFu);
}
uint32_t X(Opcode op, uint32_t rd, uint32_t ra, uint32_t rb, bool rc, bool oe) {
    return Encode(op) | (rd << 21) | (ra << 16) | (rb << 11) | (oe ? 0x400u : 0u) | (rc ? 1u : 0u);
}
uint32_t Cmpi(uint32_t crf, uint32_t ra, int32_t simm) {
    return Encode(Opcode::Cmpi) | (crf << 23) | (ra << 16) | (static_cast<uint32_t>(simm) & 0xFFFFu);
}
uint32_t Cmpli(uint32_t crf, uint32_t ra, uint32_t uimm) {
    return Encode(Opcode::Cmpli) | (crf << 23) | (ra << 16) | (uimm & 0xFFFFu);
}
uint32_t Cmp(uint32_t crf, uint32_t ra, uint32_t rb, bool logical) {
    return Encode(logical ? Opcode::Cmpl : Opcode::Cmp) | (crf << 23) | (ra << 16) | (rb << 11);
}
uint32_t Rlwinm(uint32_t ra, uint32_t rs, uint32_t sh, uint32_t mb, uint32_t me, bool rc) {
    return Encode(Opcode::Rlwinm) | (rs << 21) | (ra << 16) | (sh << 11) | (mb << 6) | (me << 1) | (rc ? 1u : 0u);
}
uint32_t B(int32_t disp, bool lk, bool aa) {
    return Encode(Opcode::B) | (static_cast<uint32_t>(disp) & 0x03FFFFFCu) | (aa ? 2u : 0u) | (lk ? 1u : 0u);
}
uint32_t Bc(uint32_t bo, uint32_t bi, int32_t disp, bool lk) {
    return Encode(Opcode::Bc) | (bo << 21) | (bi << 16) | (static_cast<uint32_t>(disp) & 0xFFFCu) | (lk ? 1u : 0u);
}
uint32_t Bclr(uint32_t bo, uint32_t bi, bool lk) { return Encode(Opcode::Bclr) | (bo << 21) | (bi << 16) | lk; }
uint32_t Bcctr(uint32_t bo, uint32_t bi, bool lk) { return Encode(Opcode::Bcctr) | (bo << 21) | (bi << 16) | lk; }
uint32_t Mtspr(uint32_t spr, uint32_t rs) { return Encode(Opcode::Mtspr) | (rs << 21) | isa::SprField(spr); }
uint32_t Mfspr(uint32_t rd, uint32_t spr) { return Encode(Opcode::Mfspr) | (rd << 21) | isa::SprField(spr); }
uint32_t Mtcrf(uint32_t crm, uint32_t rs) { return Encode(Opcode::Mtcrf) | (rs << 21) | ((crm & 0xFFu) << 12); }
uint32_t Mfcr(uint32_t rd) { return Encode(Opcode::Mfcr) | (rd << 21); }
uint32_t CrOp(Opcode op, uint32_t bd, uint32_t ba, uint32_t bb) {
    return Encode(op) | (bd << 21) | (ba << 16) | (bb << 11);
}
uint32_t Li(uint32_t rd, int32_t v) { return D(Opcode::Addi, rd, 0, v); }
uint32_t Lis(uint32_t rd, uint32_t hi) { return D(Opcode::Addis, rd, 0, static_cast<int32_t>(hi & 0xFFFFu)); }
uint32_t Ori(uint32_t ra, uint32_t rs, uint32_t uimm) { return D(Opcode::Ori, rs, ra, static_cast<int32_t>(uimm)); }
}  // namespace enc

bool SameState(const State& a, const State& b, std::string* diff) {
    char buf[200];
    auto fail = [&](const char* what, uint64_t x, uint64_t y) {
        std::snprintf(buf, sizeof buf, "%s: ref 0x%" PRIx64 " vs compiled 0x%" PRIx64, what, x, y);
        if (diff) *diff = buf;
        return false;
    };
    char name[32];
    for (int i = 0; i < 32; ++i) {
        std::snprintf(name, sizeof name, "r%d", i);
        if (a.gpr[i] != b.gpr[i]) return fail(name, a.gpr[i], b.gpr[i]);
    }
    for (int i = 0; i < 32; ++i) {
        std::snprintf(name, sizeof name, "f%d.ps0", i);
        if (a.fpr[i].ps0 != b.fpr[i].ps0) return fail(name, a.fpr[i].ps0, b.fpr[i].ps0);
        std::snprintf(name, sizeof name, "f%d.ps1", i);
        if (a.fpr[i].ps1 != b.fpr[i].ps1) return fail(name, a.fpr[i].ps1, b.fpr[i].ps1);
    }
    for (int i = 0; i < 8; ++i) {
        std::snprintf(name, sizeof name, "cr%d", i);
        if (a.cr[i] != b.cr[i]) return fail(name, static_cast<uint64_t>(a.cr[i]), static_cast<uint64_t>(b.cr[i]));
        std::snprintf(name, sizeof name, "gqr%d", i);
        if (a.gqr[i] != b.gqr[i]) return fail(name, a.gqr[i], b.gqr[i]);
    }
    if (a.lr != b.lr) return fail("lr", a.lr, b.lr);
    if (a.ctr != b.ctr) return fail("ctr", a.ctr, b.ctr);
    if (a.pc != b.pc) return fail("pc", a.pc, b.pc);
    if (a.xerCa != b.xerCa) return fail("xer.ca", a.xerCa, b.xerCa);
    if (a.xerSoOv != b.xerSoOv) return fail("xer.soov", a.xerSoOv, b.xerSoOv);
    if (a.xerByteCount != b.xerByteCount) return fail("xer.bc", a.xerByteCount, b.xerByteCount);
    if (a.xerCmpByte != b.xerCmpByte) return fail("xer.cmp", a.xerCmpByte, b.xerCmpByte);
    if (a.fpscr != b.fpscr) return fail("fpscr", a.fpscr, b.fpscr);
    if (a.msr != b.msr) return fail("msr", a.msr, b.msr);
    if (a.reserve != b.reserve) return fail("reserve", a.reserve, b.reserve);
    if (a.reserveAddress != b.reserveAddress) return fail("reserveAddress", a.reserveAddress, b.reserveAddress);
    if (a.srr0 != b.srr0) return fail("srr0", a.srr0, b.srr0);
    if (a.srr1 != b.srr1) return fail("srr1", a.srr1, b.srr1);
    for (int i = 0; i < 1024; ++i) {
        std::snprintf(name, sizeof name, "spr%d", i);
        if (a.spr[i] != b.spr[i]) return fail(name, a.spr[i], b.spr[i]);
    }
    for (int i = 0; i < 16; ++i) {
        std::snprintf(name, sizeof name, "sr%d", i);
        if (a.sr[i] != b.sr[i]) return fail(name, a.sr[i], b.sr[i]);
    }
    return true;
}

void RandomState(State& s, Rng& rng) {
    static const uint32_t kVals[] = {0, 1, 2, 3, 31, 32, 33, 63, 0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFFu,
                                     0xFFFFFFFEu, 0x8000u, 0xFFFF8000u, 0x80u, 0xFFu, 0xFFFFu};
    auto val = [&]() -> uint32_t {
        switch (rng.Below(4)) {
            case 0: return kVals[rng.Below(sizeof kVals / sizeof kVals[0])];
            case 1: return rng.Below(64);
            default: return rng.U32();
        }
    };
    std::memset(&s, 0, sizeof s);
    for (uint32_t& g : s.gpr) g = val();
    for (int64_t& c : s.cr) c = isa::CrvFromNibble(rng.Below(16));
    s.xerCa = static_cast<uint8_t>(rng.Below(2));
    s.xerSoOv = static_cast<uint8_t>(rng.Below(4));
    s.xerByteCount = static_cast<uint8_t>(rng.Below(128));
    s.msr = 0x00002032u;
    for (uint32_t& g : s.gqr) g = rng.U32() & 0x3F073F07u;
    for (Fpr& f : s.fpr) {
        // Mostly ordinary doubles (sign, exponent near 1.0), sometimes raw bits.
        const auto d = [&]() -> uint64_t {
            if (rng.Chance(20)) return rng.Next();
            return (rng.Next() & 0x800FFFFFFFFFFFFFull) | (uint64_t{1023 - 8 + rng.Below(16)} << 52);
        };
        f.ps0 = d();
        f.ps1 = d();
    }
}

Differ::Differ() {
    std::string err;
    ref_ = GuestMemory::Create(&err);
    eng_ = GuestMemory::Create(&err);
    if (!ref_ || !eng_) Fatal("frontend tests: GuestMemory::Create failed: %s", err.c_str());
    refBus_ = ref_->MakeBus();
    engBus_ = eng_->MakeBus();
    targets_[0] = X64Regs();
    targets_[1] = A64Regs();
}

namespace {
std::vector<std::pair<uint32_t, uint32_t>> Ranges(const Program& p) {
    std::vector<std::pair<uint32_t, uint32_t>> r = {{p.end, 4}};
    if (p.dataWindows) {
        r.push_back({kData1, kDataSize});
        r.push_back({kData2, kDataSize});
    }
    std::vector<uint32_t> addrs;
    for (const auto& w : p.words) addrs.push_back(w.first);
    std::sort(addrs.begin(), addrs.end());
    for (size_t i = 0; i < addrs.size();) {
        const uint32_t start = addrs[i];
        uint32_t last = start;
        while (i < addrs.size() && addrs[i] - last <= 64) last = addrs[i++];
        r.push_back({start, last + 4 - start});
    }
    for (const MemBlock& m : p.mem) r.push_back({m.address, static_cast<uint32_t>(m.bytes.size())});
    for (const auto& c : p.compare) r.push_back(c);
    return r;
}
}  // namespace

void Differ::LoadImage(uint32_t address, const uint8_t* bytes, uint32_t size) {
    ref_->Write(address, bytes, size);
    eng_->Write(address, bytes, size);
    pristine_.resize(layout::kMem1.size);
    ref_->Read(0x80000000u, pristine_.data(), layout::kMem1.size);
}

bool Differ::ReadableWindowEnd() {
#if defined(_WIN32)
    return false;
#else
    for (GuestMemory* m : {ref_.get(), eng_.get()})
        if (mprotect(m->base() + layout::kWindowSize, layout::kGuardSize, PROT_READ) != 0) return false;
    return true;
#endif
}

void Differ::ProtectCode(uint32_t address, uint32_t size) {
    eng_->SetPolicy(address, size, layout::kPolicyCode);
    engBus_.slowStore = &Differ::SlowStore;
    engBus_.user = this;
}

void Differ::SlowStore(void* user, uint32_t address, const uint8_t* bytes, uint32_t size) noexcept {
    Differ* d = static_cast<Differ*>(user);
    if (d->eng_->AnyPolicy(address, size, layout::kPolicyCode)) d->codeWritten_ = true;
    GuestMemory::SlowStoreRaw(d->eng_.get(), address, bytes, size);
}

void Differ::RestoreImage(GuestMemory& m) {
    if (pristine_.empty()) return;
    uint8_t* dirty = m.DirtyMap();
    static const uint8_t kZero[64] = {};
    for (const layout::Bank& bank : {layout::kMem1, layout::kMem2}) {
        for (uint32_t off = 0; off < bank.size; off += 64) {
            uint8_t& d = dirty[(bank.windowOffset + off) >> layout::kDirtyShift];
            if (!d) continue;
            const uint32_t guest = 0x80000000u + bank.windowOffset + off;
            m.Write(guest, bank.windowOffset == 0 ? pristine_.data() + off : kZero, 64);
            d = 0;
        }
    }
}

void Differ::Setup(GuestMemory& m, const Program& p) {
    RestoreImage(m);
    for (const auto& r : lastRanges_) m.Fill(r.first, 0, r.second);
    for (const auto& r : Ranges(p)) m.Fill(r.first, 0, r.second);
    for (const MemBlock& b : p.mem) m.Write(b.address, b.bytes.data(), static_cast<uint32_t>(b.bytes.size()));
    for (const auto& w : p.words) {
        const uint32_t be = Bswap32(w.second);
        m.Write(w.first, &be, 4);
    }
    const uint32_t zero = 0;
    m.Write(p.end, &zero, 4);
}

const Differ::Compiled* Differ::Compile(const Program& p, uint32_t pc, std::string* err) {
    auto it = cache_.find(pc);
    if (it != cache_.end()) return it->second.get();
    auto c = std::make_unique<Compiled>();
    frontend::RegionStats st;
    std::string e;
    if (!frontend::BuildRegion(engBus_, pc, p.options, c->f, &e, &st)) {
        *err = "BuildRegion: " + e;
        return nullptr;
    }
    ++stats_.regions;
    stats_.interpFallbacks += st.interpFallbacks;
    if (!Verify(c->f, &e)) {
        *err = "Verify after BuildRegion: " + e + "\n" + Print(c->f);
        return nullptr;
    }
    RunDefaultPasses(c->f);
    FuseCompareBranches(c->f);
    if (!Verify(c->f, &e)) {
        *err = "Verify after passes: " + e + "\n" + Print(c->f);
        return nullptr;
    }
    if (allocatedModes) {
        for (int t = 0; t < 2; ++t) {
            if (!Allocate(c->f, targets_[t], c->alloc[t], &e)) {
                ++stats_.allocFailures;  // the region runs plain in this mode (reported, not a frontend failure)
                continue;
            }
            if (!CheckAllocation(c->f, targets_[t], c->alloc[t], &e)) {
                *err = std::string("CheckAllocation (") + (t ? "a64" : "x64") + "): " + e + "\n" + Print(c->f);
                return nullptr;
            }
            c->allocated[t] = true;
        }
    }
    const Compiled* out = c.get();
    cache_.emplace(pc, std::move(c));
    return out;
}

bool Differ::RunEngine(const Program& p, State& s, int mode, ExitReason& reason, std::string* err) {
    struct Frame {
        const Compiled* c;
        BlockId cont;
        uint32_t ret;
    };
    std::vector<Frame> frames;
    const Compiled* cur = nullptr;
    BlockId start = 0;
    uint64_t steps = 0;
    isa::FpEnvScope env(s.fpscr);
    for (uint64_t dispatches = 0; dispatches < 4000000; ++dispatches) {
        if (!cur) {
            cur = Compile(p, s.pc, err);
            if (!cur) return false;
            start = 0;
        }
        IrInterpOptions o;
        o.maxSteps = uint64_t{1} << 26;
        if (mode > 0 && cur->allocated[mode - 1]) {
            o.allocation = &cur->alloc[mode - 1];
            o.target = &targets_[mode - 1];
        }
        const IrResult r = RunIr(cur->f, s, engBus_, start, o);
        steps += r.steps;
        if (r.kind != IrExitKind::HostExit && r.kind != IrExitKind::StepLimit && s.pc != r.target) {
            *err = "exit target differs from State::pc";
            return false;
        }
        switch (r.kind) {
            case IrExitKind::Call:
            case IrExitKind::CallIndirect:
                frames.push_back({cur, r.cont, r.retPc});
                if (frames.size() > 256) frames.erase(frames.begin());  // the depth guard
                cur = nullptr;
                break;
            case IrExitKind::Return:
                if (!frames.empty() && frames.back().ret == r.target) {  // the host return stack matches
                    cur = frames.back().c;
                    start = frames.back().cont;
                    frames.pop_back();
                } else {
                    cur = nullptr;
                }
                break;
            case IrExitKind::Exit:
            case IrExitKind::ExitIndirect: cur = nullptr; break;
            case IrExitKind::HostExit: reason = r.reason; return true;
            case IrExitKind::StepLimit: {
                char buf[96];
                std::snprintf(buf, sizeof buf, "IR step limit in the region at %08x (block %u)", cur->f.entryPc,
                              start);
                *err = buf;
                if (EnvCount("POYO_FE_DUMP", 0)) *err += "\n" + Print(cur->f);
                return false;
            }
        }
        if (steps > (uint64_t{1} << 32)) {
            *err = "engine step budget exhausted";
            return false;
        }
    }
    *err = "engine dispatch budget exhausted";
    return false;
}

std::string Differ::Lockstep(const Program& p) {
    Setup(*ref_, p);
    Setup(*eng_, p);
    auto rsp = std::make_unique<State>(p.init), esp = std::make_unique<State>(p.init);
    State &rs = *rsp, &es = *esp;
    rs.pc = es.pc = p.entry;
    isa::FpEnvScope env(es.fpscr);
    for (int region = 0; region < 100000; ++region) {
        std::string err;
        const uint32_t from = es.pc;
        const Compiled* c = Compile(p, from, &err);
        if (!c) return "lockstep: " + err;
        const State before = es;
        IrInterpOptions o;
        o.maxSteps = uint64_t{1} << 24;
        const IrResult r = RunIr(c->f, es, engBus_, 0, o);
        uint64_t n = 0;
        ExitReason why;
        {
            isa::FpEnvScope renv(rs.fpscr);
            why = interp::Run(rs, refBus_, es.pc, 1u << 20, &n);
            // A region exit to its own entry (a loop exited and re-entered): step at least once.
            if (n == 0 && r.kind != IrExitKind::HostExit) why = interp::Run(rs, refBus_, es.pc, 1u << 20, &n);
        }
        std::string d;
        if (!SameState(rs, es, &d) || (r.kind == IrExitKind::HostExit && why != r.reason)) {
            char buf[200];
            std::snprintf(buf, sizeof buf,
                          "\nlockstep: first difference after region #%d at %08x (exit kind %d to %08x, reference ran "
                          "%llu instructions): %s",
                          region, from, static_cast<int>(r.kind), es.pc, static_cast<unsigned long long>(n),
                          d.c_str());
            std::string out = buf;
            if (EnvCount("POYO_FE_DUMP", 0)) {
                out += "\n" + Print(c->f);
                (void)before;
            }
            return out;
        }
        if (r.kind == IrExitKind::HostExit || r.kind == IrExitKind::StepLimit) break;
        if (es.pc == p.end) break;
    }
    return "\nlockstep: no difference found at region exits";
}

bool Differ::Run(const Program& p, std::string* diff) {
    ++stats_.programs;
    Setup(*ref_, p);
    auto refState = std::make_unique<State>(p.init);
    State& rs = *refState;
    rs.pc = p.entry;
    ExitReason refReason;
    uint64_t executed = 0;
    {
        isa::FpEnvScope env(rs.fpscr);
        refReason = interp::Run(rs, refBus_, p.end, p.maxInstructions, &executed);
    }
    if (refReason == ExitReason::None && rs.pc != p.end) {
        ++stats_.skipped;
        lastRanges_ = Ranges(p);
        return true;
    }
    stats_.refInstructions += executed;
    ++stats_.compared;
    cache_.clear();
    const auto ranges = Ranges(p);
    const int modes = allocatedModes ? 3 : 1;
    static const char* const kModeNames[] = {"plain", "x64-allocated", "a64-allocated"};
    bool ok = true;
    for (int mode = 0; mode < modes && ok; ++mode) {
        Setup(*eng_, p);
        auto engState = std::make_unique<State>(p.init);
        State& es = *engState;
        es.pc = p.entry;
        ExitReason engReason = ExitReason::None;
        std::string err;
        char head[160];
        std::snprintf(head, sizeof head, "%s [%s]: ", p.name.c_str(), kModeNames[mode]);
        codeWritten_ = false;
        const bool ran = RunEngine(p, es, mode, engReason, &err);
        if (codeWritten_) {
            ++stats_.selfModifying;
            --stats_.compared;
            break;
        }
        if (!ran) {
            if (diff) *diff = head + err;
            ok = false;
            break;
        }
        const bool refEnd = refReason == ExitReason::None;
        const bool engEnd = engReason == ExitReason::Invalid && es.pc == p.end;
        if (refEnd != engEnd || (!refEnd && engReason != refReason)) {
            char buf[160];
            std::snprintf(buf, sizeof buf, "exit: ref reason %d pc %08x vs compiled reason %d pc %08x",
                          static_cast<int>(refReason), rs.pc, static_cast<int>(engReason), es.pc);
            if (diff) *diff = head + std::string(buf);
            ok = false;
            break;
        }
        std::string d;
        if (!SameState(rs, es, &d)) {
            if (diff) *diff = head + d;
            ok = false;
            break;
        }
        std::vector<uint8_t> x, y;
        for (const auto& r : ranges) {
            x.resize(r.second);
            y.resize(r.second);
            ref_->Read(r.first, x.data(), r.second);
            eng_->Read(r.first, y.data(), r.second);
            if (x != y) {
                uint32_t i = 0;
                while (x[i] == y[i]) ++i;
                char buf[160];
                std::snprintf(buf, sizeof buf, "memory %08x: ref %02x vs compiled %02x", r.first + i, x[i], y[i]);
                if (diff) *diff = head + std::string(buf);
                ok = false;
                break;
            }
        }
    }
    if (!ok && diff && !codeWritten_ && EnvCount("POYO_FE_LOCKSTEP", 1)) *diff += Lockstep(p);
    lastRanges_ = ranges;
    return ok;
}

}  // namespace fe_test
