// x86-64 backend end to end: real PPC programs (the Dolphin oracle's case generator, every instruction family) go
// through the frontend (BuildRegion), the default passes, the allocator with the backend's registers and the
// backend, compiled on demand from the test lookup and run natively (calls on the host return stack, interpreter
// fallback through PoyoThunkInterp); State and memory must equal the reference interpreter's (src/interp).
// POYO_X64_E2E_COUNT: cases per family.
#include "harness.h"
#include "backend_x64_test_support.h"

#include "backend/common/thunks.h"
#include "case_gen.h"
#include "frontend/frontend.h"
#include "interp/interp.h"
#include "ir/passes.h"
#include "ir/print.h"
#include "isa/cr.h"
#include "isa/fpenv.h"
#include "oracle_protocol.h"
#include "runtime/jit_abi.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

using namespace poyopc;
using namespace poyo_x64;

namespace {

constexpr uint32_t kData1 = 0x80100000u, kData2 = 0x90100000u, kDataSize = 0x10000u;

struct Ctx {
    uint32_t end = 0;
    std::unordered_map<uint32_t, uint32_t> cache;
    std::string error;
    uint32_t regions = 0;
};

uint32_t CompileOnDemand(Harness* h, State* s, uint32_t pc, void* user) noexcept {
    Ctx& c = *static_cast<Ctx*>(user);
    if (pc == c.end) {
        s->pc = pc;
        return h->stubs().exitStub;
    }
    auto it = c.cache.find(pc);
    if (it != c.cache.end()) return it->second;
    ir::Function f;
    std::string err;
    if (!frontend::BuildRegion(h->natBus(), pc, frontend::RegionOptions{}, f, &err)) {
        if (c.error.empty()) c.error = "BuildRegion: " + err;
        s->pc = pc;
        return h->stubs().exitStub;
    }
    ir::RunDefaultPasses(f);
    uint32_t off = 0;
    if (!h->Compile(f, h->target(), &off, &err)) {
        if (c.error.empty()) c.error = "compile: " + err + "\n" + ir::Print(f);
        s->pc = pc;
        return h->stubs().exitStub;
    }
    ++c.regions;
    c.cache[pc] = off;
    return off;
}

void Setup(GuestMemory& m, const oracle::Case& c) {
    std::vector<uint8_t> zero(kDataSize, 0);
    m.Write(kData1, zero.data(), kDataSize);
    m.Write(kData2, zero.data(), kDataSize);
    for (const oracle::MemInit& mi : c.memInit) m.Write(mi.address, mi.bytes.data(), static_cast<uint32_t>(mi.bytes.size()));
    for (size_t i = 0; i < c.code.size(); ++i) {
        const uint32_t be = Bswap32(c.code[i]);
        m.Write(c.start + 4 * static_cast<uint32_t>(i), &be, 4);
    }
    const uint32_t zeroWord = 0;
    m.Write(c.EndPc(), &zeroWord, 4);
}

void InitState(State& s, const oracle::Case& c) {
    std::memset(&s, 0, sizeof s);
    const oracle::RegState& in = c.init;
    for (int i = 0; i < 32; ++i) s.gpr[i] = in.gpr[i];
    isa::CrvUnpack(in.cr, s.cr);
    s.lr = in.lr;
    s.ctr = in.ctr;
    SetXer(s, in.xer);
    s.fpscr = in.fpscr;
    s.msr = in.msr;
    for (int i = 0; i < 8; ++i) s.gqr[i] = in.gqr[i];
    for (int i = 0; i < 32; ++i) {
        s.fpr[i].ps0 = in.fpr[i][0];
        s.fpr[i].ps1 = in.fpr[i][1];
    }
    s.spr[spr::kHid0] = 0x0011c664;
    s.spr[spr::kHid2] = 0xe0000000;
    s.spr[spr::kHid4] = 0x83900000;
    s.spr[spr::kPvr] = 0x00087102;
    s.pc = c.start;
}

bool SameRange(Harness& h, uint32_t a, uint32_t n, std::string* diff) {
    std::vector<uint8_t> x(n), y(n);
    h.nat().Read(a, x.data(), n);
    h.ref().Read(a, y.data(), n);
    for (uint32_t i = 0; i < n; ++i)
        if (x[i] != y[i]) {
            char buf[96];
            std::snprintf(buf, sizeof buf, "memory 0x%08x: native %02x vs ref %02x", a + i, x[i], y[i]);
            *diff = buf;
            return false;
        }
    return true;
}

bool SameArch(const State& a, const State& b, std::string* diff) {
    char buf[128];
    auto fail = [&](const char* what, uint64_t x, uint64_t y) {
        std::snprintf(buf, sizeof buf, "%s: native 0x%llx vs ref 0x%llx", what, (unsigned long long)x, (unsigned long long)y);
        *diff = buf;
        return false;
    };
    for (int i = 0; i < 32; ++i) {
        if (a.gpr[i] != b.gpr[i]) return fail("gpr", a.gpr[i], b.gpr[i]);
        if (a.fpr[i].ps0 != b.fpr[i].ps0 || a.fpr[i].ps1 != b.fpr[i].ps1) return fail("fpr", a.fpr[i].ps0, b.fpr[i].ps0);
    }
    for (int i = 0; i < 8; ++i) {
        if (a.cr[i] != b.cr[i]) return fail("cr", static_cast<uint64_t>(a.cr[i]), static_cast<uint64_t>(b.cr[i]));
        if (a.gqr[i] != b.gqr[i]) return fail("gqr", a.gqr[i], b.gqr[i]);
    }
    if (a.lr != b.lr) return fail("lr", a.lr, b.lr);
    if (a.ctr != b.ctr) return fail("ctr", a.ctr, b.ctr);
    if (a.pc != b.pc) return fail("pc", a.pc, b.pc);
    if (a.xerCa != b.xerCa || a.xerSoOv != b.xerSoOv || a.xerByteCount != b.xerByteCount)
        return fail("xer", GetXer(a), GetXer(b));
    if (a.fpscr != b.fpscr) return fail("fpscr", a.fpscr, b.fpscr);
    if (a.msr != b.msr) return fail("msr", a.msr, b.msr);
    if (a.srr0 != b.srr0 || a.srr1 != b.srr1) return fail("srr", a.srr0, b.srr0);
    if (a.reserve != b.reserve || (a.reserve && a.reserveAddress != b.reserveAddress)) return fail("reserve", a.reserve, b.reserve);
    if (std::memcmp(a.spr, b.spr, sizeof a.spr) != 0) return fail("spr", 0, 0);
    return true;
}

void RunFamilies(const backend::X64Options& base, const char* name) {
    backend::X64Options o = base;
    o.interpThunk = &PoyoThunkInterp;
    Harness h(o);
    REQUIRE(h.ok());
    const char* env = std::getenv("POYO_X64_E2E_COUNT");
    const uint32_t count = env ? static_cast<uint32_t>(std::atoi(env)) : 400;
    Ctx ctx;
    h.compileHook = &CompileOnDemand;
    h.compileUser = &ctx;
    uint64_t compared = 0, skipped = 0, failures = 0;
    auto ref = std::make_unique<State>();
    auto nat = std::make_unique<State>();
    for (oracle::gen::Family fam : oracle::gen::AllFamilies()) {
        oracle::gen::GenOptions go;
        go.seed = poyo_test::Seed() + static_cast<uint64_t>(fam) * 1000003u;
        go.count = count;
        for (const oracle::Case& c : oracle::gen::Generate(fam, go)) {
            Setup(h.ref(), c);
            InitState(*ref, c);
            ir::ExitReason refReason;
            uint64_t executed = 0;
            {
                isa::FpEnvScope fe(ref->fpscr);
                refReason = interp::Run(*ref, h.refBus(), c.EndPc(), c.MaxInstructions(), &executed);
            }
            if (refReason == ir::ExitReason::None && ref->pc != c.EndPc()) {
                ++skipped;
                continue;
            }
            Setup(h.nat(), c);
            InitState(*nat, c);
            ctx.end = c.EndPc();
            ctx.cache.clear();
            ctx.error.clear();
            h.MaybeReset();
            const RunResult r = h.Enter(*nat, h.stubs().compileStub);
            std::string diff;
            const bool refEnd = refReason == ir::ExitReason::None;
            const bool natEnd = (r.status == abi::kStatusStop && nat->pc == c.EndPc()) ||
                                (r.status == abi::kStatusHostExit && r.reason == static_cast<uint32_t>(ir::ExitReason::Invalid) &&
                                 nat->pc == c.EndPc());
            bool ok = ctx.error.empty();
            if (!ok) diff = ctx.error;
            if (ok && (refEnd != natEnd ||
                       (!refEnd && (r.status != abi::kStatusHostExit || r.reason != static_cast<uint32_t>(refReason))))) {
                char buf[160];
                std::snprintf(buf, sizeof buf, "exit: ref reason %d pc %08x vs native status %u reason %u pc %08x",
                              static_cast<int>(refReason), ref->pc, r.status, r.reason, nat->pc);
                diff = buf;
                ok = false;
            }
            if (ok) ok = SameArch(*nat, *ref, &diff);
            if (ok) ok = SameRange(h, kData1, kDataSize, &diff) && SameRange(h, kData2, kDataSize, &diff);
            for (const oracle::MemRange& mr : c.memRead)
                if (ok) ok = SameRange(h, mr.address, mr.length, &diff);
            if (!ok) {
                CHECK_MSG(false, "%s %s case %u (%s): %s", name, oracle::gen::FamilyName(fam), c.id, c.name.c_str(),
                          diff.c_str());
                if (++failures > 10) return;
            }
            ++compared;
        }
    }
    std::printf("x64 e2e %s: %llu cases compared (%llu skipped), %u regions compiled\n", name,
                (unsigned long long)compared, (unsigned long long)skipped, ctx.regions);
}

}  // namespace

TEST(x64_e2e_host) { RunFamilies(backend::X64Options{}, "host"); }

TEST(x64_e2e_baseline) {
    backend::X64Options o;
    o.features = CpuFeatures{};
    RunFamilies(o, "baseline");
}
