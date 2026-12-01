// Hook results (Return / ContinueAt / RunOriginal / Exit), hooked pcs as region boundaries (fall-through, in-region
// branches, call continuations), SetHook invalidation (after compiling, and while the region is on the host stack),
// and the disk cache / Precompile never reusing code that would run past a hooked pc. Both engine modes.
#include "harness.h"
#include "runtime_cache_test_util.h"
#include "runtime_test_util.h"

#include "poyopc/engine.h"

#include <chrono>
#include <cstdio>

using namespace rt_test;
using poyopc::Engine;
using poyopc::ExitKind;
using poyopc::HookFn;
using poyopc::HookResult;
using poyopc::RunResult;
using poyopc::State;

namespace {

constexpr uint32_t kF = 0x80010000u;  // functions under test
constexpr uint32_t kG = 0x80011000u;
constexpr uint32_t kCaller = 0x80012000u;

// A configurable hook: counts, adds to r3, optionally sets State::pc (ContinueAt) or another hook, returns `result`.
struct Hk {
    int calls = 0;
    HookResult result = HookResult::Return;
    uint32_t addR3 = 0;
    uint32_t continueAt = 0;
    Engine* engine = nullptr;
    uint32_t setPc = 0;  // SetHook(setPc, setFn, setUser) on the first call
    HookFn setFn = nullptr;
    void* setUser = nullptr;
    uint32_t seenPc = 0;
};
HookResult Generic(State& s, void* user) noexcept {
    Hk& h = *static_cast<Hk*>(user);
    ++h.calls;
    h.seenPc = s.pc;
    s.gpr[3] += h.addR3;
    if (h.result == HookResult::ContinueAt) s.pc = h.continueAt;
    if (h.setPc) {
        h.engine->SetHook(h.setPc, h.setFn, h.setUser);
        h.setPc = 0;
    }
    return h.result;
}

uint32_t CallR3(Machine& m, uint32_t pc, uint32_t r3, ExitKind expect = ExitKind::Returned) {
    State s = NewState();
    s.gpr[3] = r3;
    const RunResult r = m.engine->Call(s, pc);
    CHECK_MSG(r.kind == expect, "exit kind %d, expected %d", static_cast<int>(r.kind), static_cast<int>(expect));
    return s.gpr[3];
}

// A caller that calls `target` with a proper frame and returns r3 + 0 (so the call goes through the host return
// stack and the continuation runs after the callee).
void LoadCaller(Machine& m, uint32_t target) {
    Asm a(kCaller);
    a.stwu(r1, -16, r1);
    a.mflr(r0);
    a.stw(r0, 20, r1);
    a.blTo(target);
    a.addi(r3, r3, 0x4000);
    a.lwz(r0, 20, r1);
    a.mtlr(r0);
    a.addi(r1, r1, 16);
    a.blr();
    a.Finish();
    m.Load(a);
}

}  // namespace

TEST(RuntimeHooks_ResultKinds) {
    ForBothModes([](Mode mode) {
        auto m = Machine::Create(mode);
        // F: li r3, 1; li r3, 2; addi r3, r3, 10; blr
        Asm f(kF);
        f.li(r3, 1);
        f.li(r3, 2);
        f.addi(r3, r3, 10);
        f.blr();
        f.Finish();
        m->Load(f);
        LoadCaller(*m, kF);
        Hk h;
        m->engine->SetHook(kF, &Generic, &h);
        // Return: the hook stands in for F.
        h.addR3 = 5;
        CHECK_EQ(CallR3(*m, kF, 1), 6u);
        CHECK_EQ(CallR3(*m, kCaller, 1), 0x4006u);
        CHECK_EQ(h.seenPc, kF);
        // ContinueAt: skip F's first two words.
        h.result = HookResult::ContinueAt;
        h.continueAt = kF + 8;
        h.addR3 = 0;
        CHECK_EQ(CallR3(*m, kF, 7), 17u);
        CHECK_EQ(CallR3(*m, kCaller, 7), 0x4011u);
        // RunOriginal: F as if not hooked, after the hook.
        h.result = HookResult::RunOriginal;
        h.addR3 = 1000;
        CHECK_EQ(CallR3(*m, kF, 7), 12u);  // F overwrites r3
        CHECK_EQ(CallR3(*m, kCaller, 7), 0x400Cu);
        // Exit: Call returns HookExit with the state as the hook left it.
        h.result = HookResult::Exit;
        h.addR3 = 3;
        CHECK_EQ(CallR3(*m, kF, 7, ExitKind::HookExit), 10u);
        CHECK_EQ(CallR3(*m, kCaller, 7, ExitKind::HookExit), 10u);
        CHECK_EQ(h.calls, 8);
        // Cleared: the guest code runs.
        m->engine->ClearHook(kF);
        CHECK_EQ(CallR3(*m, kF, 7), 12u);
        CHECK_EQ(CallR3(*m, kCaller, 7), 0x400Cu);
        CHECK_EQ(h.calls, 8);
    });
}

TEST(RuntimeHooks_RunOriginalBranchBackFiresAgain) {
    ForBothModes([](Mode mode) {
        auto m = Machine::Create(mode);
        // F: entry: addi r3, r3, 1; cmpwi r3, 5; blt entry; blr  -- every branch back to the hooked entry fires it.
        Asm f(kF);
        const int entry = f.Label();
        f.Bind(entry);
        f.addi(r3, r3, 1);
        f.cmpwi(0, r3, 5);
        f.blt(entry);
        f.blr();
        f.Finish();
        m->Load(f);
        LoadCaller(*m, kF);
        Hk h;
        h.result = HookResult::RunOriginal;
        m->engine->SetHook(kF, &Generic, &h);
        CHECK_EQ(CallR3(*m, kF, 0), 5u);
        CHECK_EQ(h.calls, 5);
        CHECK_EQ(CallR3(*m, kCaller, 0), 0x4005u);
        CHECK_EQ(h.calls, 10);
    });
}

TEST(RuntimeHooks_MidFunctionFallThrough) {
    ForBothModes([](Mode mode) {
        auto m = Machine::Create(mode);
        // F: li r3, 1; [M] addi r3, r3, 1; addi r3, r3, 100; blr
        Asm f(kF);
        f.li(r3, 1);
        f.addi(r3, r3, 1);
        f.addi(r3, r3, 100);
        f.blr();
        f.Finish();
        m->Load(f);
        LoadCaller(*m, kF);
        CHECK_EQ(CallR3(*m, kF, 0), 102u);  // compiled without the hook first
        Hk h;
        h.addR3 = 1000;
        h.result = HookResult::RunOriginal;
        m->engine->SetHook(kF + 4, &Generic, &h);  // after the region compiled: it is dropped
        CHECK_EQ(CallR3(*m, kF, 0), 1102u);
        CHECK_EQ(h.calls, 1);
        CHECK_EQ(h.seenPc, kF + 4);
        CHECK_EQ(CallR3(*m, kCaller, 0), 0x4000u + 1102u);
        CHECK_EQ(h.calls, 2);
        h.result = HookResult::ContinueAt;  // skip the hooked instruction
        h.continueAt = kF + 8;
        CHECK_EQ(CallR3(*m, kF, 0), 1101u);
        h.result = HookResult::Exit;  // leave mid-function
        CHECK_EQ(CallR3(*m, kCaller, 0, ExitKind::HookExit), 1001u);
        m->engine->ClearHook(kF + 4);
        CHECK_EQ(CallR3(*m, kF, 0), 102u);
        CHECK_EQ(CallR3(*m, kCaller, 0), 0x4000u + 102u);
        CHECK_EQ(h.calls, 4);
    });
}

TEST(RuntimeHooks_InRegionBranchAndCallContinuation) {
    ForBothModes([](Mode mode) {
        auto m = Machine::Create(mode);
        // F: cmpwi r3, 0; beq T; li r4, 1; T: addi r5, r5, 1; bl G; [C] addi r3, r3, 7; ...; blr
        // G: addi r3, r3, 1; blr (a small leaf: may be inlined, which must not hide C)
        Asm f(kF);
        const int t = f.Label();
        f.stwu(r1, -16, r1);
        f.mflr(r0);
        f.stw(r0, 20, r1);
        f.cmpwi(0, r3, 0);
        f.beq(t);
        f.li(r4, 1);
        f.Bind(t);
        f.addi(r5, r5, 1);
        f.blTo(kG);
        const uint32_t cont = f.pc();
        f.addi(r3, r3, 7);
        f.lwz(r0, 20, r1);
        f.mtlr(r0);
        f.addi(r1, r1, 16);
        f.blr();
        f.Finish();
        m->Load(f);
        const uint32_t target = f.org() + 6 * 4;
        Asm g(kG);
        g.addi(r3, r3, 1);
        g.blr();
        g.Finish();
        m->Load(g);
        CHECK_EQ(CallR3(*m, kF, 0), 8u);
        Hk branch, after;
        branch.addR3 = 100;
        branch.result = HookResult::RunOriginal;
        after.addR3 = 1000;
        after.result = HookResult::RunOriginal;
        m->engine->SetHook(target, &Generic, &branch);
        m->engine->SetHook(cont, &Generic, &after);
        CHECK_EQ(CallR3(*m, kF, 0), 1108u);  // taken branch to T
        CHECK_EQ(CallR3(*m, kF, 5), 1113u);  // fall-through into T
        CHECK_EQ(branch.calls, 2);
        CHECK_EQ(after.calls, 2);
        CHECK_EQ(branch.seenPc, target);
        CHECK_EQ(after.seenPc, cont);
        // A hook inside the small leaf: never inlined past it.
        Hk leaf;
        leaf.addR3 = 10000;
        leaf.result = HookResult::RunOriginal;
        m->engine->SetHook(kG + 4, &Generic, &leaf);  // G's blr
        CHECK_EQ(CallR3(*m, kF, 0), 11108u);
        CHECK_EQ(leaf.calls, 1);
    });
}

TEST(RuntimeHooks_SetHookWhileRegionOnStack) {
    ForBothModes([](Mode mode) {
        auto m = Machine::Create(mode);
        // F: frame; bl G; [Y] addi r3, r3, 1; frame; blr. G is hooked; its hook hooks Y, inside F's compiled region,
        // while F waits for the call to return.
        Asm f(kF);
        f.stwu(r1, -16, r1);
        f.mflr(r0);
        f.stw(r0, 20, r1);
        f.blTo(kG);
        const uint32_t y = f.pc();
        f.addi(r3, r3, 1);
        f.lwz(r0, 20, r1);
        f.mtlr(r0);
        f.addi(r1, r1, 16);
        f.blr();
        f.Finish();
        m->Load(f);
        Asm g(kG);
        g.blr();
        g.Finish();
        m->Load(g);
        CHECK_EQ(CallR3(*m, kF, 0), 1u);  // F compiled, no hooks
        Hk hy;
        hy.addR3 = 100;
        hy.result = HookResult::RunOriginal;
        Hk hg;
        hg.addR3 = 10;
        hg.engine = m->engine.get();
        hg.setPc = y;
        hg.setFn = &Generic;
        hg.setUser = &hy;
        m->engine->SetHook(kG, &Generic, &hg);
        CHECK_EQ(CallR3(*m, kF, 0), 111u);
        CHECK_EQ(hg.calls, 1);
        CHECK_EQ(hy.calls, 1);
        CHECK_EQ(CallR3(*m, kF, 0), 111u);
        CHECK_EQ(hy.calls, 2);
    });
}

TEST(RuntimeHooks_DiskCacheAndPrecompile) {
    if (!Machine::Create(Mode::Native)->native) return;  // the disk cache stores native code only
    cache_test::TempDir dir;
    // F: li r3, 1; [M] addi r3, r3, 2; addi r3, r3, 4; blr
    Asm f(kF);
    f.li(r3, 1);
    f.addi(r3, r3, 2);
    f.addi(r3, r3, 4);
    f.blr();
    f.Finish();
    const uint32_t mPc = kF + 4;
    {
        auto m = Machine::Create(Mode::Native, cache_test::CacheOptions(dir.path(), 1));
        m->Load(f);
        CHECK_EQ(CallR3(*m, kF, 0), 7u);
        m->engine->FlushDiskCache();
        CHECK(m->engine->GetCompileStats().diskStored >= 1);
    }
    {  // reused while nothing is hooked
        auto m = Machine::Create(Mode::Native, cache_test::CacheOptions(dir.path(), 1));
        m->Load(f);
        CHECK_EQ(CallR3(*m, kF, 0), 7u);
        CHECK(m->engine->GetCompileStats().diskLoaded >= 1);
    }
    {  // not reused once a pc it decoded is hooked: the hook fires
        auto m = Machine::Create(Mode::Native, cache_test::CacheOptions(dir.path(), 1));
        m->Load(f);
        Hk h;
        h.addR3 = 100;
        h.result = HookResult::RunOriginal;
        m->engine->SetHook(mPc, &Generic, &h);
        CHECK_EQ(CallR3(*m, kF, 0), 107u);
        CHECK_EQ(h.calls, 1);
        CHECK_EQ(m->engine->GetCompileStats().diskLoaded, 0u);
        m->engine->FlushDiskCache();
    }
    {  // and the record built with the hook does not shadow the full one once the hook is gone
        auto m = Machine::Create(Mode::Native, cache_test::CacheOptions(dir.path(), 1));
        m->Load(f);
        CHECK_EQ(CallR3(*m, kF, 0), 7u);
    }
    {  // Precompile with the hook set, and a hook set after Precompile installed F
        auto m = Machine::Create(Mode::Native, cache_test::CacheOptions("", 2));
        m->Load(f);
        Hk h;
        h.addR3 = 100;
        h.result = HookResult::RunOriginal;
        m->engine->SetHook(mPc, &Generic, &h);
        const uint32_t pcs[] = {kF};
        m->engine->Precompile(pcs, 1);
        m->engine->WaitForPrecompile();
        CHECK_EQ(CallR3(*m, kF, 0), 107u);
        CHECK_EQ(h.calls, 1);
        m->engine->ClearHook(mPc);
        auto m2 = Machine::Create(Mode::Native, cache_test::CacheOptions("", 2));
        m2->Load(f);
        m2->engine->Precompile(pcs, 1);
        m2->engine->WaitForPrecompile();
        CHECK(m2->engine->GetCompileStats().precompiled >= 1);
        Hk h2;
        h2.addR3 = 100;
        h2.result = HookResult::RunOriginal;
        m2->engine->SetHook(mPc, &Generic, &h2);
        CHECK_EQ(CallR3(*m2, kF, 0), 107u);
        CHECK_EQ(h2.calls, 1);
    }
}

// Cost of reaching a hook from compiled code (bl to the hooked pc: hook stub -> runtime -> host function -> return),
// against a plain guest call, and of RunOriginal (the hook, then the original code). Printed, not checked.
TEST(RuntimeHooks_DispatchCost) {
    ForBothModes([](Mode mode) {
        auto m = Machine::Create(mode);
        Asm f(kF);
        f.mflr(r0);  // writes LR: not inlined, so the plain call is a real one
        f.mtlr(r0);
        f.addi(r3, r3, 1);
        f.blr();
        f.Finish();
        m->Load(f);
        // loop(r4 = n): frame; mtctr r4; loop: bl F; bdnz loop; frame; blr
        Asm a(kCaller);
        const int loop = a.Label();
        a.stwu(r1, -16, r1);
        a.mflr(r0);
        a.stw(r0, 20, r1);
        a.mtctr(r4);
        a.Bind(loop);
        a.blTo(kF);
        a.bdnz(loop);
        a.lwz(r0, 20, r1);
        a.mtlr(r0);
        a.addi(r1, r1, 16);
        a.blr();
        a.Finish();
        m->Load(a);
        Hk h;
        constexpr uint32_t kN = 200000;
        const char* names[] = {"guest call", "hook (Return)", "hook (RunOriginal)"};
        for (int kind = 0; kind < 3; ++kind) {
            if (kind == 1) {
                h.addR3 = 1;
                m->engine->SetHook(kF, &Generic, &h);
            }
            if (kind == 2) {
                h.addR3 = 0;
                h.result = HookResult::RunOriginal;
            }
            State s = NewState();
            s.gpr[4] = 1000;
            m->engine->Call(s, kCaller);  // compile
            s = NewState();
            s.gpr[4] = kN;
            const auto t0 = std::chrono::steady_clock::now();
            const RunResult r = m->engine->Call(s, kCaller);
            const double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count();
            CHECK(r.kind == ExitKind::Returned);
            CHECK_EQ(s.gpr[3], kN);
            std::fprintf(stderr, "  %s: %s %.1f ns per call\n", ModeName(mode), names[kind], ns / kN);
        }
    });
}

// Regression for leaf-hook executable-code UAF: a leaf hook returning non-Return (RunOriginal / ContinueAt) while
// arena reclamation runs inside LeafHookFallbackFromCode must return into permanent stub memory (< stubs_.end),
// never into the reclaimed leaf-hook trampoline.
TEST(RuntimeHooks_LeafFallbackSurvivesReclaim) {
    ForBothModes([](Mode mode) {
        auto m = Machine::Create(mode);
        constexpr uint32_t kAlt = 0x80011000u;
        constexpr uint32_t kFlushHook = 0x80013000u;
        // kF: r3 += 10; blr
        Asm f(kF);
        f.addi(r3, r3, 10);
        f.blr();
        f.Finish();
        m->Load(f);
        // kAlt: r3 += 20; blr
        Asm alt(kAlt);
        alt.addi(r3, r3, 20);
        alt.blr();
        alt.Finish();
        m->Load(alt);
        // kFlushHook: blr (no-op until hooked to call Flush() + Return)
        Asm fl(kFlushHook);
        fl.blr();
        fl.Finish();
        m->Load(fl);
        // kCaller: frame; bl kFlushHook; bl kF; bl kF; restore; blr
        Asm caller(kCaller);
        caller.stwu(r1, -16, r1);
        caller.mflr(r0);
        caller.stw(r0, 20, r1);
        caller.blTo(kFlushHook);
        caller.blTo(kF);
        caller.blTo(kF);
        caller.lwz(r0, 20, r1);
        caller.mtlr(r0);
        caller.addi(r1, r1, 16);
        caller.blr();
        caller.Finish();
        m->Load(caller);

        struct Ctx {
            Engine* engine = nullptr;
            uint32_t calls = 0;
            uint32_t altPc = 0;
        } ctx{m->engine.get(), 0, kAlt};

        m->engine->SetLeafHook(
            kF,
            [](State& s, void* u) noexcept -> HookResult {
                auto* c = static_cast<Ctx*>(u);
                const uint32_t n = c->calls++;
                if (n == 0) return HookResult::RunOriginal;
                if (n == 1) {
                    s.pc = c->altPc;
                    return HookResult::ContinueAt;
                }
                s.gpr[3] += 1;
                return HookResult::Return;
            },
            &ctx);

        // Prime compilation + leaf stub before installing the flushing hook.
        CHECK_EQ(CallR3(*m, kCaller, 1), 31u);  // 1 + 10 (RunOriginal) + 20 (ContinueAt kAlt)
        ctx.calls = 0;
        m->engine->SetHook(
            kFlushHook,
            [](State&, void* u) noexcept -> HookResult {
                // Flush() marks reclaimPending_ = true while active_ > 0; returning Return takes HookFromCode's
                // lock-free fast path without reclaiming yet, so reclaim runs inside LeafHookFallbackFromCode when
                // kCaller immediately calls kF and its leaf hook returns RunOriginal.
                static_cast<Engine*>(u)->Flush();
                return HookResult::Return;
            },
            m->engine.get());
        const uint64_t reclaimsBefore = m->stats().reclaims;
        CHECK_EQ(CallR3(*m, kCaller, 5), 35u);  // 5 + 10 + 20
        if (m->native) CHECK(m->stats().reclaims > reclaimsBefore);
    });
}
