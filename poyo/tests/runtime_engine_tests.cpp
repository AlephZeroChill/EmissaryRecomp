// End-to-end tests of the Engine through its public API (plus the runtime's introspection counters), on real PPC
// programs assembled into guest memory. Every test runs in both modes (native backend where the host has one, and
// the IR interpreter) and, where meaningful, compares the final State and memory with the reference interpreter.
#include "runtime_test_util.h"

#include <atomic>
#include <chrono>
#include <thread>

using namespace rt_test;
using poyo::Engine;
using poyo::EngineOptions;
using poyo::ExitKind;
using poyo::HookResult;
using poyo::RunResult;
using poyo::State;
using poyo::ir::ExitReason;

namespace {

constexpr uint32_t kCode = 0x80003000u;
constexpr uint32_t kData = 0x80100000u;

// Standard prologue / epilogue (16-byte frame, LR saved at 20(r1), r31 / r30 at 12 / 8).
void Prologue(Asm& a) {
    a.stwu(r1, -16, r1);
    a.mflr(r0);
    a.stw(r0, 20, r1);
    a.stw(r31, 12, r1);
    a.stw(r30, 8, r1);
}
void Epilogue(Asm& a) {
    a.lwz(r30, 8, r1);
    a.lwz(r31, 12, r1);
    a.lwz(r0, 20, r1);
    a.mtlr(r0);
    a.addi(r1, r1, 16);
    a.blr();
}

const char* KindName(ExitKind k) {
    switch (k) {
        case ExitKind::Returned: return "Returned";
        case ExitKind::Syscall: return "Syscall";
        case ExitKind::Rfi: return "Rfi";
        case ExitKind::Trap: return "Trap";
        case ExitKind::Invalid: return "Invalid";
        case ExitKind::HookExit: return "HookExit";
        case ExitKind::Stopped: return "Stopped";
    }
    return "?";
}

ExitKind KindOf(ExitReason r) {
    switch (r) {
        case ExitReason::None: return ExitKind::Returned;
        case ExitReason::Syscall: return ExitKind::Syscall;
        case ExitReason::Rfi: return ExitKind::Rfi;
        case ExitReason::Trap: return ExitKind::Trap;
        case ExitReason::Invalid: return ExitKind::Invalid;
        case ExitReason::Breakpoint: return ExitKind::Stopped;
    }
    return ExitKind::Stopped;
}

// Engine::Call vs the reference interpreter from the same state; compares kinds, states (pc too for host exits)
// and the given memory range. Returns the engine's final state.
State CallAndCompare(Machine& m, const State& init, uint32_t pc, ExitKind expect, uint32_t memAt = kData,
                     uint32_t memSize = 0x1000) {
    State s = init;
    State r = init;
    const RunResult got = m.engine->Call(s, pc);
    const ExitReason want = m.RefCall(r, pc);
    CHECK_MSG(got.kind == expect, "engine exit %s, expected %s", KindName(got.kind), KindName(expect));
    CHECK_MSG(KindOf(want) == expect, "reference exit %s, expected %s", KindName(KindOf(want)), KindName(expect));
    std::string diff;
    CHECK_MSG(SameState(s, r, &diff, expect != ExitKind::Returned), "state differs from the reference: %s",
              diff.c_str());
    CHECK_MSG(SameMemory(m, memAt, memSize, &diff), "memory differs from the reference: %s", diff.c_str());
    CHECK_MSG(SameMemory(m, kStackTop - 0x1000, 0x1000, &diff), "stack differs from the reference: %s", diff.c_str());
    return s;
}

uint32_t CallR3(Machine& m, uint32_t pc, uint32_t r3 = 0) {
    State s = NewState();
    s.gpr[3] = r3;
    const RunResult got = m.engine->Call(s, pc);
    CHECK_MSG(got.kind == ExitKind::Returned, "exit %s at %08X", KindName(got.kind), s.pc);
    return s.gpr[3];
}

// li r3, value as a word (for patching).
uint32_t LiR3(int32_t value) { return interp_test::DForm(Opcode::Addi, 3, 0, value); }

// A function at `at`: li r3, value; blr.
Asm ConstFn(uint32_t at, int32_t value) {
    Asm a(at);
    a.li(r3, value);
    a.blr();
    a.Finish();
    return a;
}

// A guest routine that stores r5 to the address in r4 (stw r5, 0(r4); blr).
Asm StoreFn(uint32_t at) {
    Asm a(at);
    a.stw(r5, 0, r4);
    a.blr();
    a.Finish();
    return a;
}

uint64_t Regions(const Machine& m) {
    const auto s = m.stats();
    return s.nativeRegions + s.irRegions;
}

}  // namespace

TEST(Runtime_Modes) {
    // Native mode must really be native wherever a backend exists; IR mode never is.
    auto ir = Machine::Create(Mode::Ir);
    CHECK(!ir->native);
    auto native = Machine::Create(Mode::Native);
    std::fprintf(stderr, "  native backend: %s\n", native->native ? "yes" : "no (IR-interpreter mode only)");
}

TEST(Runtime_StraightLine) {
    ForBothModes([](Mode mode) {
        auto m = Machine::Create(mode);
        Asm a(kCode);
        a.li(r3, 5);
        a.addi(r3, r3, 7);
        a.li(r4, 3);
        a.mullw(r5, r3, r4);
        a.add(r3, r5, r3);
        a.subf(r6, r4, r3);
        a.cmpwi(0, r6, 45);
        a.cmplwi(1, r3, 100);
        a.blr();
        a.Finish();
        m->Load(a);
        const State s = CallAndCompare(*m, NewState(), kCode, ExitKind::Returned);
        CHECK_EQ(s.gpr[3], 48u);
        CHECK_EQ(s.gpr[6], 45u);
        CHECK_EQ(s.lr, kSentinel);
    });
}

TEST(Runtime_Loop) {
    ForBothModes([](Mode mode) {
        auto m = Machine::Create(mode);
        Asm a(kCode);
        a.li(r3, 0);
        a.li(r4, 1000);
        a.mtctr(r4);
        a.li(r5, 0);
        a.LoadImm(r6, kData);
        const int loop = a.Label();
        a.Bind(loop);
        a.addi(r5, r5, 1);
        a.add(r3, r3, r5);
        a.slwi(r7, r5, 2);
        a.stwx(r3, r6, r7);
        a.bdnz(loop);
        // a second loop on a compare
        a.li(r8, 0);
        const int loop2 = a.Label();
        a.Bind(loop2);
        a.addi(r8, r8, 3);
        a.cmpwi(0, r8, 300);
        a.blt(loop2);
        a.blr();
        a.Finish();
        m->Load(a);
        const State s = CallAndCompare(*m, NewState(), kCode, ExitKind::Returned, kData, 0x1000);
        CHECK_EQ(s.gpr[3], 500500u);
        CHECK_EQ(s.gpr[8], 300u);
        CHECK_EQ(m->Read32(kData + 4000), 500500u);
    });
}

namespace {
// fib(r3) recursively; returns in r3.
Asm FibProgram(uint32_t at) {
    Asm a(at);
    const int fib = a.Label(), base = a.Label();
    a.Bind(fib);
    a.cmpwi(0, r3, 2);
    a.blt(base);
    Prologue(a);
    a.mr(r31, r3);
    a.addi(r3, r31, -1);
    a.bl(fib);
    a.mr(r30, r3);
    a.addi(r3, r31, -2);
    a.bl(fib);
    a.add(r3, r3, r30);
    Epilogue(a);
    a.Bind(base);
    a.blr();
    a.Finish();
    return a;
}

// sum(r3) = r3 + sum(r3 - 1), sum(0) = 0, recursively (one frame per level).
Asm SumProgram(uint32_t at) {
    Asm a(at);
    const int sum = a.Label(), zero = a.Label();
    a.Bind(sum);
    a.cmpwi(0, r3, 0);
    a.beq(zero);
    Prologue(a);
    a.mr(r31, r3);
    a.addi(r3, r3, -1);
    a.bl(sum);
    a.add(r3, r3, r31);
    Epilogue(a);
    a.Bind(zero);
    a.blr();
    a.Finish();
    return a;
}
}  // namespace

TEST(Runtime_RecursionFib) {
    ForBothModes([](Mode mode) {
        auto m = Machine::Create(mode);
        m->Load(FibProgram(kCode));
        State init = NewState();
        init.gpr[3] = 20;
        const State s = CallAndCompare(*m, init, kCode, ExitKind::Returned);
        CHECK_EQ(s.gpr[3], 6765u);
        CHECK_EQ(s.gpr[1], kStackTop);
    });
}

TEST(Runtime_DeepRecursionPastBudget) {
    // 30,000 nested guest calls with a 16 KiB host stack budget (~1,000 frames): the return stack resets many times
    // and the returns go through the mismatch path.
    ForBothModes([](Mode mode) {
        EngineOptions o;
        o.hostStackBudget = 16u << 10;
        auto m = Machine::Create(mode, o);
        m->Load(SumProgram(kCode));
        State init = NewState();
        init.gpr[3] = 30000;
        const State s = CallAndCompare(*m, init, kCode, ExitKind::Returned, kStackTop - 0x80000, 0x80000);
        CHECK_EQ(s.gpr[3], 450015000u);
        // And again with the default budget (no resets), from the cache.
        auto m2 = Machine::Create(mode);
        m2->Load(SumProgram(kCode));
        init.gpr[3] = 20000;
        const State s2 = CallAndCompare(*m2, init, kCode, ExitKind::Returned);
        CHECK_EQ(s2.gpr[3], 200010000u);
    });
}

TEST(Runtime_LongjmpAndLrTricks) {
    // setjmp / longjmp across five guest frames (the host frames go stale: mismatch path), and a callee that returns
    // past the instruction after its call site (LR + 4).
    ForBothModes([](Mode mode) {
        auto m = Machine::Create(mode);
        constexpr uint32_t kBuf = kData + 0x100;
        Asm a(kCode);
        const int setjmp = a.Label(), longjmp = a.Label(), deep = a.Label(), dojmp = a.Label(), after = a.Label(),
                  skip = a.Label();
        Prologue(a);
        a.LoadImm(r10, kBuf);
        a.li(r29, 0);
        a.bl(skip);
        a.li(r29, 77);  // skipped
        a.bl(setjmp);
        a.cmpwi(0, r3, 0);
        a.bne(after);
        a.li(r3, 5);
        a.bl(deep);
        a.li(r3, 99);  // never reached
        a.Bind(after);
        a.addi(r3, r3, 100);
        a.add(r3, r3, r29);
        Epilogue(a);
        a.Bind(setjmp);
        a.mflr(r11);
        a.stw(r11, 0, r10);
        a.stw(r1, 4, r10);
        a.li(r3, 0);
        a.blr();
        a.Bind(longjmp);
        a.lwz(r11, 0, r10);
        a.lwz(r1, 4, r10);
        a.mtlr(r11);
        a.li(r3, 1);
        a.blr();
        a.Bind(deep);
        a.cmpwi(0, r3, 0);
        a.beq(dojmp);
        a.stwu(r1, -16, r1);
        a.mflr(r0);
        a.stw(r0, 20, r1);
        a.addi(r3, r3, -1);
        a.bl(deep);
        a.lwz(r0, 20, r1);
        a.mtlr(r0);
        a.addi(r1, r1, 16);
        a.blr();
        a.Bind(dojmp);
        a.b(longjmp);
        a.Bind(skip);
        a.mflr(r11);
        a.addi(r11, r11, 4);
        a.mtlr(r11);
        a.blr();
        a.Finish();
        m->Load(a);
        const State s = CallAndCompare(*m, NewState(), kCode, ExitKind::Returned);
        CHECK_EQ(s.gpr[3], 101u);
        CHECK_EQ(s.gpr[1], kStackTop);
        // A second run from the cache.
        const State s2 = CallAndCompare(*m, NewState(), kCode, ExitKind::Returned);
        CHECK_EQ(s2.gpr[3], 101u);
    });
}

TEST(Runtime_FunctionPointerTable) {
    ForBothModes([](Mode mode) {
        auto m = Machine::Create(mode);
        constexpr uint32_t kTable = kData + 0x200;
        constexpr uint32_t kFns = 0x80004000u;
        const int32_t adds[4] = {1, 10, -3, 100};
        for (uint32_t i = 0; i < 4; ++i) {
            Asm f(kFns + i * 0x40);
            f.addi(r3, r3, adds[i]);
            f.mullw(r3, r3, r3);
            f.blr();
            f.Finish();
            m->Load(f);
        }
        for (uint32_t i = 0; i < 16; ++i) m->Write32(kTable + 4 * i, kFns + ((i * 7) & 3) * 0x40);
        Asm a(kCode);
        Prologue(a);
        a.LoadImm(r30, kTable);
        a.li(r31, 0);
        a.li(r3, 7);
        const int loop = a.Label();
        a.Bind(loop);
        a.slwi(r4, r31, 2);
        a.lwzx(r5, r30, r4);
        a.mtctr(r5);
        a.bctrl();
        a.addi(r31, r31, 1);
        a.cmpwi(0, r31, 16);
        a.blt(loop);
        Epilogue(a);
        a.Finish();
        m->Load(a);
        CallAndCompare(*m, NewState(), kCode, ExitKind::Returned);
    });
}

TEST(Runtime_HostExits) {
    ForBothModes([](Mode mode) {
        auto m = Machine::Create(mode);
        // sc: exit with pc after it; Run continues to the return.
        Asm a(kCode);
        a.li(r3, 1);
        a.sc();
        a.addi(r3, r3, 2);
        a.blr();
        a.Finish();
        m->Load(a);
        State s = CallAndCompare(*m, NewState(), kCode, ExitKind::Syscall);
        CHECK_EQ(s.pc, kCode + 8);
        CHECK_EQ(s.gpr[3], 1u);
        State r = s;
        RunResult res = m->engine->Run(s, s.pc);
        CHECK(res.kind == ExitKind::Returned);
        CHECK(m->RefRun(r, r.pc) == ExitReason::None);
        CHECK_EQ(s.gpr[3], 3u);
        std::string diff;
        CHECK_MSG(SameState(s, r, &diff), "%s", diff.c_str());

        // An undecodable word.
        Asm b(kCode + 0x100);
        b.li(r3, 1);
        b.Word(0);
        b.blr();
        b.Finish();
        m->Load(b);
        s = CallAndCompare(*m, NewState(), kCode + 0x100, ExitKind::Invalid);
        CHECK_EQ(s.pc, kCode + 0x104);

        // A taken trap.
        Asm c(kCode + 0x200);
        c.li(r3, 1);
        c.trap();
        c.blr();
        c.Finish();
        m->Load(c);
        s = CallAndCompare(*m, NewState(), kCode + 0x200, ExitKind::Trap);
        CHECK_EQ(s.pc, kCode + 0x204);

        // A host exit two calls deep, then Run resumes and the calls return through the dispatch path.
        Asm d(kCode + 0x300);
        const int inner = d.Label();
        Prologue(d);
        d.li(r3, 4);
        d.bl(inner);
        d.addi(r3, r3, 1);
        Epilogue(d);
        d.Bind(inner);
        d.sc();
        d.mullw(r3, r3, r3);
        d.blr();
        d.Finish();
        m->Load(d);
        s = CallAndCompare(*m, NewState(), kCode + 0x300, ExitKind::Syscall);
        r = s;
        res = m->engine->Run(s, s.pc);
        CHECK(res.kind == ExitKind::Returned);
        CHECK(m->RefRun(r, r.pc) == ExitReason::None);
        CHECK_EQ(s.gpr[3], 17u);
        CHECK_MSG(SameState(s, r, &diff), "%s", diff.c_str());
    });
}

namespace {
struct HookCtx {
    Engine* engine = nullptr;
    uint32_t callee = 0;
    int calls = 0;
};
HookResult DoubleR3(State& s, void* user) noexcept {
    ++static_cast<HookCtx*>(user)->calls;
    s.gpr[3] *= 2;
    return HookResult::Return;
}
HookResult LeaveHook(State& s, void* user) noexcept {
    ++static_cast<HookCtx*>(user)->calls;
    s.gpr[3] = 0xDEAD;
    return HookResult::Exit;
}
// r3 += 1, then calls the guest function ctx->callee re-entrantly, then r3 += 1000.
HookResult ReentrantHook(State& s, void* user) noexcept {
    auto* ctx = static_cast<HookCtx*>(user);
    ++ctx->calls;
    const uint32_t lr = s.lr;
    s.gpr[3] += 1;
    const RunResult r = ctx->engine->Call(s, ctx->callee);
    if (r.kind != ExitKind::Returned) return HookResult::Exit;
    s.lr = lr;
    s.gpr[3] += 1000;
    return HookResult::Return;
}
}  // namespace

TEST(Runtime_Hooks) {
    ForBothModes([](Mode mode) {
        auto m = Machine::Create(mode);
        constexpr uint32_t kH = 0x80004000u, kH2 = 0x80004100u, kG = 0x80004200u, kH3 = 0x80004300u;
        m->Load(ConstFn(kH, 0));   // guest code under the hook: li r3, 0
        m->Load(ConstFn(kH3, 0));
        Asm g(kG);
        g.mullw(r3, r3, r3);
        g.blr();
        g.Finish();
        m->Load(g);
        // main: r3 = 21; bl H; r3 += 1
        Asm a(kCode);
        Prologue(a);
        a.li(r3, 21);
        a.blTo(kH);
        a.addi(r3, r3, 1);
        Epilogue(a);
        a.Finish();
        m->Load(a);

        CHECK_EQ(CallR3(*m, kCode), 1u);  // no hook yet: the guest function runs (and is compiled)
        HookCtx ctx;
        m->engine->SetHook(kH, &DoubleR3, &ctx);
        CHECK_EQ(CallR3(*m, kCode), 43u);  // the hook wins over the compiled region
        CHECK_EQ(ctx.calls, 1);
        CHECK_EQ(CallR3(*m, kH, 5), 10u);  // a hook called directly returns to the sentinel
        m->engine->SetHook(kH + 0x02000000u, &DoubleR3, &ctx);  // through a MEM1 mirror: the same hook
        CHECK_EQ(CallR3(*m, kCode), 43u);
        m->engine->ClearHook(kH);
        CHECK_EQ(CallR3(*m, kCode), 1u);  // the guest code again

        // A hook that leaves: HookExit with the state as the hook left it.
        HookCtx leave;
        m->engine->SetHook(kH3, &LeaveHook, &leave);
        Asm b(kCode + 0x100);
        Prologue(b);
        b.li(r3, 1);
        b.blTo(kH3);
        b.li(r3, 2);
        Epilogue(b);
        b.Finish();
        m->Load(b);
        State s = NewState();
        RunResult res = m->engine->Call(s, kCode + 0x100);
        CHECK(res.kind == ExitKind::HookExit);
        CHECK_EQ(s.gpr[3], 0xDEADu);
        CHECK_EQ(s.pc, kH3);
        CHECK_EQ(leave.calls, 1);

        // A hook that calls back into guest code (nested trampolines on one host stack).
        HookCtx re;
        re.engine = m->engine.get();
        re.callee = kG;
        m->engine->SetHook(kH2, &ReentrantHook, &re);
        Asm c(kCode + 0x200);
        Prologue(c);
        c.li(r3, 4);
        c.blTo(kH2);
        c.addi(r3, r3, 1);
        c.mr(r31, r3);
        c.li(r3, 2);
        c.blTo(kH2);  // again, from the cache
        c.add(r3, r3, r31);
        Epilogue(c);
        c.Finish();
        m->Load(c);
        s = NewState();
        res = m->engine->Call(s, kCode + 0x200);
        CHECK(res.kind == ExitKind::Returned);
        CHECK_EQ(s.gpr[3], 1026u + 1009u);
        CHECK_EQ(re.calls, 2);
        CHECK_EQ(s.gpr[1], kStackTop);
    });
}

TEST(Runtime_SelfModifyingCode) {
    ForBothModes([](Mode mode) {
        auto m = Machine::Create(mode);
        constexpr uint32_t kF = 0x80005000u, kP = 0x80006000u;
        m->Load(ConstFn(kF, 1));
        m->Load(StoreFn(kP));
        CHECK_EQ(CallR3(*m, kF), 1u);
        const uint64_t invalidated = m->stats().invalidated;
        // A guest store into the compiled function's first word.
        State s = NewState();
        s.gpr[4] = kF;
        s.gpr[5] = LiR3(2);
        CHECK(m->engine->Call(s, kP).kind == ExitKind::Returned);
        CHECK(m->stats().invalidated > invalidated);
        CHECK_EQ(CallR3(*m, kF), 2u);

        // The same inside one activation: call F, patch it, call it again.
        Asm main(kCode);
        Prologue(main);
        main.blTo(kF);
        main.mr(r31, r3);
        main.LoadImm(r4, kF);
        main.LoadImm(r5, LiR3(3));
        main.blTo(kP);
        main.blTo(kF);
        main.add(r3, r3, r31);
        Epilogue(main);
        main.Finish();
        m->Load(main);
        State init = NewState();
        // Reference memory gets the same patch history.
        m->ref->Write(kF, "\x38\x60\x00\x02", 4);
        CallAndCompare(*m, init, kCode, ExitKind::Returned, kF, 16);
        CHECK_EQ(CallR3(*m, kCode), 6u);  // F is now li r3, 3 and stays patched
    });
}

TEST(Runtime_StoreToUndecodedWordInCodePage) {
    // Like P+'s variable at 0x807824D4 right after its hook: a word in a code page that no region decoded. Stores
    // to it take the slow path but invalidate nothing.
    ForBothModes([](Mode mode) {
        auto m = Machine::Create(mode);
        constexpr uint32_t kF = 0x80005000u, kVar = kF + 8, kW = 0x80006000u;
        m->Load(ConstFn(kF, 1));
        Asm w(kW);
        w.LoadImm(r4, kVar);
        w.lwz(r5, 0, r4);
        w.addi(r5, r5, 1);
        w.stw(r5, 0, r4);
        w.blr();
        w.Finish();
        m->Load(w);
        CHECK_EQ(CallR3(*m, kF), 1u);
        CHECK(m->mem().Policy(kF) & poyo::layout::kPolicyCode);
        CallR3(*m, kW);
        const uint64_t regions = Regions(*m);
        const uint64_t invalidated = m->stats().invalidated;
        for (int i = 0; i < 9; ++i) CallR3(*m, kW);
        CHECK_EQ(m->Read32(kVar), 10u);
        CHECK_EQ(m->stats().invalidated, invalidated);
        CHECK_EQ(CallR3(*m, kF), 1u);
        CHECK_EQ(Regions(*m), regions);  // nothing was recompiled
    });
}

TEST(Runtime_HostInvalidateRange) {
    ForBothModes([](Mode mode) {
        auto m = Machine::Create(mode);
        constexpr uint32_t kF = 0x80005000u;
        m->Load(ConstFn(kF, 1));
        CHECK_EQ(CallR3(*m, kF), 1u);
        const uint32_t be = poyo::Bswap32(LiR3(3));
        m->mem().Write(kF, &be, 4);  // a host write without InvalidateRange: the cached code still runs
        CHECK_EQ(CallR3(*m, kF), 1u);
        m->engine->InvalidateRange(kF + 2, 1);  // any byte of the word
        CHECK_EQ(CallR3(*m, kF), 3u);
        // A range that touches no decoded word invalidates nothing.
        const uint64_t invalidated = m->stats().invalidated;
        m->engine->InvalidateRange(kF + 8, 0x100);
        m->engine->InvalidateRange(0x81000000u, 0x10000);
        CHECK_EQ(m->stats().invalidated, invalidated);
        // A huge range.
        m->engine->InvalidateRange(0x80000000u, 0x02000000u);
        CHECK(m->stats().invalidated > invalidated);
        CHECK(!(m->mem().Policy(kF) & poyo::layout::kPolicyCode));
        CHECK_EQ(CallR3(*m, kF), 3u);
    });
}

TEST(Runtime_Mem1MirrorAliasing) {
    ForBothModes([](Mode mode) {
        auto m = Machine::Create(mode);
        constexpr uint32_t kF = 0x80005000u, kP = 0x80006000u;
        m->Load(ConstFn(kF, 1));
        m->Load(StoreFn(kP));
        CHECK_EQ(CallR3(*m, kF), 1u);
        // Executing through a mirror reuses the region; the uncached view is not fetchable (guest_map.h IsFetchable).
        const uint64_t regions = Regions(*m);
        CHECK_EQ(CallR3(*m, kF + 0x02000000u), 1u);
        {
            State s = NewState();
            CHECK(m->engine->Call(s, kF + 0x40000000u).kind == ExitKind::Invalid);
            CHECK_EQ(s.pc, kF + 0x40000000u);
        }
        CHECK_EQ(Regions(*m), regions);
        const auto patch = [&](uint32_t address, int32_t value) {
            State s = NewState();
            s.gpr[4] = address;
            s.gpr[5] = LiR3(value);
            CHECK(m->engine->Call(s, kP).kind == ExitKind::Returned);
        };
        patch(0x82005000u, 4);  // MEM1 copy 1
        CHECK_EQ(CallR3(*m, kF), 4u);
        CHECK_EQ(CallR3(*m, kF + 0x06000000u), 4u);
        patch(0xC0005000u, 5);  // the uncached view
        CHECK_EQ(CallR3(*m, kF), 5u);
        CHECK_EQ(CallR3(*m, kF + 0x02000000u), 5u);
        patch(0x86005000u, 6);  // copy 3, after running through copies 1 and 3
        CHECK_EQ(CallR3(*m, kF + 0x02000000u), 6u);
        CHECK_EQ(CallR3(*m, kF + 0x06000000u), 6u);
        // Host invalidation through a mirror.
        const uint32_t be = poyo::Bswap32(LiR3(7));
        m->mem().Write(kF, &be, 4);
        m->engine->InvalidateRange(0x84005000u, 4);
        CHECK_EQ(CallR3(*m, kF), 7u);
        // Code in MEM2 (no mirrors).
        m->Load(ConstFn(0x90001000u, 8));
        CHECK_EQ(CallR3(*m, 0x90001000u), 8u);
        patch(0xD0001000u, 9);
        CHECK_EQ(CallR3(*m, 0x90001000u), 9u);
    });
}

namespace {
HookResult ContinueAtPhysical(State& s, void*) noexcept {
    s.pc = 0x00005100u;  // a physical-view pc: not fetchable
    return HookResult::ContinueAt;
}
}  // namespace

// Instruction fetch only from [0x80000000, 0xA0000000) (guest_map.h IsFetchable, DESIGN.md): a region is keyed by
// canonical pc but computes absolute pcs from the view it was built for, so reaching it through the physical (0x0) or
// uncached (0xC) view must not run it: every way of getting there is an Invalid exit at that pc, in the reference
// interpreter, the IR interpreter and native code alike (CallAndCompare checks all three agree).
TEST(Runtime_FetchOnlyFromCachedView) {
    ForBothModes([](Mode mode) {
        auto m = Machine::Create(mode);
        // G reads its own pc: mflr r0; bl pc+4; mflr r3; mtlr r0; blr. Compiled for the cached view first.
        constexpr uint32_t kG = 0x80005100u;
        Asm g(kG);
        g.mflr(r0);
        g.Word(interp_test::B(4, true));
        g.mflr(r3);
        g.mtlr(r0);
        g.blr();
        g.Finish();
        m->Load(g);
        CHECK_EQ(CallR3(*m, kG), kG + 8);
        const uint64_t regions = Regions(*m);
        for (uint32_t view : {0x80000000u, 0x40000000u}) {  // G's physical (0x0) and uncached (0xC) views
            const uint32_t at = kG + view;
            // Entries from C++ (Call / Run).
            State s = CallAndCompare(*m, NewState(), at, ExitKind::Invalid);
            CHECK_EQ(s.pc, at);
            CHECK_EQ(s.gpr[3], 0u);  // nothing ran
            s = NewState();
            CHECK(m->engine->Run(s, at).kind == ExitKind::Invalid);
            CHECK_EQ(s.pc, at);
            // Indirect transfers from compiled code: bctr, bctrl (LR written first), blr.
            for (int form = 0; form < 3; ++form) {
                Asm a(kCode + 0x400 * static_cast<uint32_t>(form));
                Prologue(a);
                a.LoadImm(r5, at);
                if (form == 2) {
                    a.mtlr(r5);
                    a.blr();
                } else {
                    a.mtctr(r5);
                    if (form == 0) a.bctr();
                    else a.bctrl();
                    Epilogue(a);
                }
                a.Finish();
                m->Load(a);
                s = CallAndCompare(*m, NewState(), a.org(), ExitKind::Invalid);
                CHECK_EQ(s.pc, at);
                if (form == 1) CHECK_EQ(s.lr, a.org() + 4 * 9);  // bctrl's return address (prologue 5, lis / ori, mtctr)
            }
            // Direct transfers (AA=1: the only branches that reach another view, and only its low 32 MiB, so the
            // physical one): ba / bla / bca.
            for (int form = 0; form < 3 && at < 0x02000000u; ++form) {
                Asm a(kCode + 0x1000 + 0x400 * static_cast<uint32_t>(form));
                a.li(r3, 7);
                if (form == 0) a.Word(interp_test::B(static_cast<int32_t>(at), false, true));       // ba
                else if (form == 1) a.Word(interp_test::B(static_cast<int32_t>(at), true, true));   // bla
                else a.Word(interp_test::Bc(20, 0, static_cast<int32_t>(at), false, true));        // bca always
                a.blr();
                a.Finish();
                m->Load(a);
                s = CallAndCompare(*m, NewState(), a.org(), ExitKind::Invalid);
                CHECK_EQ(s.pc, at);
                CHECK_EQ(s.gpr[3], 7u);
            }
        }
        CHECK_EQ(Regions(*m) - regions, 9u);  // the callers only (6 + 3): none was built for another view of G
        // A hook continuing at an unfetchable pc.
        constexpr uint32_t kH = 0x80006100u;
        m->Load(ConstFn(kH, 0));
        m->engine->SetHook(kH, &ContinueAtPhysical, nullptr);
        Asm c(kCode + 0x2000);
        Prologue(c);
        c.blTo(kH);
        Epilogue(c);
        c.Finish();
        m->Load(c);
        State s = NewState();
        CHECK(m->engine->Call(s, c.org()).kind == ExitKind::Invalid);
        CHECK_EQ(s.pc, 0x00005100u);
        s = NewState();
        CHECK(m->engine->Call(s, kH).kind == ExitKind::Invalid);  // the same from C++
        CHECK_EQ(s.pc, 0x00005100u);
        // Code still runs from the cached view, through the sentinel as before.
        CHECK_EQ(CallR3(*m, kG), kG + 8);
    });
}

// EngineOptions::mapLowBranchesToMem1: Wii mod IBAT1 aliasing of virtual [0, MEM1) onto 0x80000000.. for direct
// absolute branches (ba / bla / bca), used by Gecko codes such as Project+ / Cobalt ("BA and BLA are usable").
TEST(Runtime_MapLowBranchesToMem1) {
    ForBothModes([](Mode mode) {
        EngineOptions opt;
        opt.mapLowBranchesToMem1 = true;
        auto m = Machine::Create(mode, opt);
        constexpr uint32_t kCallee = 0x800249E4u;
        constexpr uint32_t kLowCallee = kCallee & 0x01FFFFFFu;
        constexpr uint32_t kShortCallee = 0x80005100u;
        constexpr uint32_t kLowShort = kShortCallee & 0x01FFFFFFu;
        // Callee at 0x800249E4: addi r3, r3, 40; blr.
        {
            Asm g(kCallee);
            g.addi(r3, r3, 40);
            g.blr();
            g.Finish();
            m->Load(g);
        }
        // Callee at 0x80005100 (within 16-bit bca reach): addi r3, r3, 9; blr.
        {
            Asm g(kShortCallee);
            g.addi(r3, r3, 9);
            g.blr();
            g.Finish();
            m->Load(g);
        }
        // 1. ba 0x000249E4 (tail jump to 0x800249E4)
        {
            Asm a(kCode);
            a.addi(r3, r3, 2);
            a.Word(interp_test::B(static_cast<int32_t>(kLowCallee), false, true));
            a.Finish();
            m->Load(a);
            CHECK_EQ(CallR3(*m, a.org(), 5), 47u);
        }
        // 2. bla 0x000249E4 (call to 0x800249E4, returns to caller)
        {
            Asm a(kCode + 0x100);
            Prologue(a);
            a.addi(r3, r3, 3);
            a.Word(interp_test::B(static_cast<int32_t>(kLowCallee), true, true));
            a.addi(r3, r3, 1);
            Epilogue(a);
            a.Finish();
            m->Load(a);
            CHECK_EQ(CallR3(*m, a.org(), 10), 54u);
        }
        // 3. bca 20, 0, 0x00005100 (absolute conditional branch to 0x80005100)
        {
            Asm a(kCode + 0x200);
            a.addi(r3, r3, 4);
            a.Word(interp_test::Bc(20, 0, static_cast<int32_t>(kLowShort), false, true));
            a.blr();
            a.Finish();
            m->Load(a);
            CHECK_EQ(CallR3(*m, a.org(), 7), 20u);
        }
        // 4. Out-of-MEM1 absolute target (negative sign-extended LI -> 0xFFF00000) still faults with Invalid.
        {
            Asm a(kCode + 0x300);
            a.Word(interp_test::B(-0x100000, false, true));
            a.Finish();
            m->Load(a);
            State s = NewState();
            CHECK(m->engine->Call(s, a.org()).kind == ExitKind::Invalid);
            CHECK_EQ(s.pc, 0xFFF00000u);
        }
    });
}

TEST(Runtime_Icbi) {
    ForBothModes([](Mode mode) {
        auto m = Machine::Create(mode);
        constexpr uint32_t kF = 0x80005000u, kI = 0x80006000u;
        m->Load(ConstFn(kF, 1));
        Asm a(kI);
        a.icbi(0, r4);
        a.blr();
        a.Finish();
        m->Load(a);
        CHECK_EQ(CallR3(*m, kF), 1u);
        const uint32_t be = poyo::Bswap32(LiR3(6));
        m->mem().Write(kF, &be, 4);
        CHECK_EQ(CallR3(*m, kF), 1u);  // stale until someone flushes
        State s = NewState();
        s.gpr[4] = kF + 0x14;  // any address in the 32-byte line
        CHECK(m->engine->Call(s, kI).kind == ExitKind::Returned);
        CHECK_EQ(CallR3(*m, kF), 6u);
    });
}

TEST(Runtime_Flush) {
    ForBothModes([](Mode mode) {
        auto m = Machine::Create(mode);
        m->Load(FibProgram(kCode));
        CHECK_EQ(CallR3(*m, kCode, 15), 610u);
        const uint64_t regions = Regions(*m);
        const uint64_t reclaims = m->stats().reclaims;
        m->engine->Flush();
        CHECK_EQ(m->stats().reclaims, reclaims + 1);
        CHECK(!(m->mem().Policy(kCode) & poyo::layout::kPolicyCode));
        CHECK_EQ(CallR3(*m, kCode, 15), 610u);
        CHECK(Regions(*m) > regions);
    });
}

namespace {
constexpr uint32_t kManyFns = 1500;
constexpr uint32_t kManyBase = 0x80010000u;
constexpr uint32_t kManyTable = 0x80200000u;

// kManyFns functions (addi r3, r3, i & 7; blr) reached through a table, three passes: far more code than a small
// arena holds.
void LoadMany(Machine& m) {
    for (uint32_t i = 0; i < kManyFns; ++i) {
        Asm f(kManyBase + i * 0x20);
        f.addi(r3, r3, static_cast<int32_t>(i & 7));
        f.slwi(r4, r3, 1);
        f.add(r3, r3, r4);
        f.blr();
        f.Finish();
        m.Load(f);
        m.Write32(kManyTable + 4 * i, kManyBase + i * 0x20);
    }
    Asm a(kCode);
    Prologue(a);
    a.LoadImm(r30, kManyTable);
    a.li(r29, 3);
    const int pass = a.Label(), loop = a.Label();
    a.Bind(pass);
    a.li(r31, 0);
    a.Bind(loop);
    a.slwi(r4, r31, 2);
    a.lwzx(r5, r30, r4);
    a.mtctr(r5);
    a.bctrl();
    a.addi(r31, r31, 1);
    a.cmplwi(0, r31, kManyFns);
    a.blt(loop);
    a.addi(r29, r29, -1);
    a.cmpwi(0, r29, 0);
    a.bne(pass);
    Epilogue(a);
    a.Finish();
    m.Load(a);
}

HookResult CallMainHook(State& s, void* user) noexcept {
    auto* ctx = static_cast<HookCtx*>(user);
    ++ctx->calls;
    const uint32_t lr = s.lr;
    const RunResult r = ctx->engine->Call(s, ctx->callee);
    s.lr = lr;
    return r.kind == ExitKind::Returned ? HookResult::Return : HookResult::Exit;
}
}  // namespace

TEST(Runtime_ArenaExhaustion) {
    ForBothModes([](Mode mode) {
        EngineOptions o;
        o.codeBytes = 64u << 10;
        auto m = Machine::Create(mode, o);
        LoadMany(*m);
        State init = NewState();
        init.gpr[3] = 1;
        CallAndCompare(*m, init, kCode, ExitKind::Returned);
        if (m->native) {
            const auto st = m->stats();
            CHECK(st.reclaims >= 1);
            std::fprintf(stderr, "  arena: %llu native regions, %llu reclaims, %llu IR stand-ins\n",
                         static_cast<unsigned long long>(st.nativeRegions),
                         static_cast<unsigned long long>(st.reclaims),
                         static_cast<unsigned long long>(st.irFallbacks));
        }
        // Nested activation (a hook calling the same code): the arena is reclaimed under the outer activation's
        // compiled frames, which then return through the stale-return stub (jit_abi.h "Reclamation").
        HookCtx ctx;
        ctx.engine = m->engine.get();
        ctx.callee = kCode;
        constexpr uint32_t kH = 0x80008000u;
        m->engine->SetHook(kH, &CallMainHook, &ctx);
        Asm outer(0x80009000u);
        Prologue(outer);
        outer.blTo(kH);
        Epilogue(outer);
        outer.Finish();
        m->Load(outer);
        State s = NewState();
        s.gpr[3] = 1;
        State r = NewState();
        r.gpr[3] = 1;
        CHECK(m->engine->Call(s, 0x80009000u).kind == ExitKind::Returned);
        CHECK(m->RefCall(r, kCode) == ExitReason::None);
        CHECK_EQ(s.gpr[3], r.gpr[3]);
        CHECK_EQ(ctx.calls, 1);
        if (m->native) {
            const auto st = m->stats();
            CHECK(st.worldStops >= 1);
            CHECK(st.framesRewritten >= 1);
        }
    });
}

namespace {
struct Spin {
    std::atomic<uint64_t> count{0};
};
HookResult CountHook(State& s, void* user) noexcept {
    static_cast<Spin*>(user)->count.fetch_add(1, std::memory_order_relaxed);
    return HookResult::Return;
}
}  // namespace

TEST(Runtime_RequestStopFromAnotherThread) {
    ForBothModes([](Mode mode) {
        auto m = Machine::Create(mode);
        constexpr uint32_t kH = 0x80004000u, kG = 0x80004100u;
        Spin spin;
        m->engine->SetHook(kH, &CountHook, &spin);
        Asm g(kG);
        g.addi(r3, r3, 1);
        g.blr();
        g.Finish();
        m->Load(g);
        // loop: bl G; bl H; b loop  (every transfer is compiled after the first pass)
        Asm a(kCode);
        const int loop = a.Label();
        a.Bind(loop);
        a.blTo(kG);
        a.blTo(kH);
        a.b(loop);
        a.Finish();
        m->Load(a);
        for (int round = 0; round < 2; ++round) {
            State s = NewState();
            RunResult res;
            const uint64_t before = spin.count.load();
            std::thread t([&] { res = m->engine->Run(s, kCode); });
            while (spin.count.load() < before + 1000) std::this_thread::yield();
            m->engine->RequestStop();
            t.join();
            CHECK(res.kind == ExitKind::Stopped);
            CHECK(s.gpr[3] >= 1000u);
        }
        // A guest loop without hooks: only compiled calls.
        Asm b(kCode + 0x100);
        const int loop2 = b.Label();
        b.Bind(loop2);
        b.blTo(kG);
        b.b(loop2);
        b.Finish();
        m->Load(b);
        State s = NewState();
        RunResult res;
        std::thread t([&] { res = m->engine->Run(s, kCode + 0x100); });
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        m->engine->RequestStop();
        t.join();
        CHECK(res.kind == ExitKind::Stopped);
        // Running again after a stop works.
        s = NewState();
        CHECK_EQ(CallR3(*m, kG, 41), 42u);
    });
}

TEST(Runtime_TimebaseAndSprs) {
    ForBothModes([](Mode mode) {
        auto m = Machine::Create(mode);
        static uint64_t tb;
        tb = 0x0000000100000005ull;
        m->engine->SetTimebase([](void*) noexcept -> uint64_t { return tb; }, nullptr);
        Asm a(kCode);
        a.Word(interp_test::SprOp(Opcode::Mftb, 3, 268));
        a.Word(interp_test::SprOp(Opcode::Mftb, 4, 269));
        a.blr();
        a.Finish();
        m->Load(a);
        State s = NewState();
        CHECK(m->engine->Call(s, kCode).kind == ExitKind::Returned);
        CHECK_EQ(s.gpr[3], 5u);
        CHECK_EQ(s.gpr[4], 1u);
    });
}

namespace {
struct Rng {
    uint64_t s;
    explicit Rng(uint64_t seed) : s(seed ? seed : 1) {}
    uint32_t Next() {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return static_cast<uint32_t>(s >> 11);
    }
    uint32_t Below(uint32_t n) { return Next() % n; }
};

constexpr uint32_t kRandFns = 0x80040000u, kRandTable = 0x80300000u, kRandData = 0x80310000u;

// Random acyclic call graphs: functions with integer ops, loads / stores into a data page, forward conditional skips,
// small counted loops, direct calls and calls through a function-pointer table to later functions.
void LoadRandomProgram(Machine& m, Rng& rng, uint32_t fns) {
    for (uint32_t i = 0; i < fns; ++i) m.Write32(kRandTable + 4 * i, kRandFns + i * 0x400);
    for (uint32_t i = 0; i < fns; ++i) {
        Asm a(kRandFns + i * 0x400);
        Prologue(a);
        a.LoadImm(r30, kRandData);
        const auto reg = [&] { return r3 + rng.Below(9); };
        const auto alu = [&] {
            const uint32_t d = reg(), x = reg(), y = reg();
            switch (rng.Below(5)) {
                case 0: a.addi(d, x, static_cast<int32_t>(rng.Below(200)) - 100); break;
                case 1: a.add(d, x, y); break;
                case 2: a.mullw(d, x, y); break;
                case 3: a.subf(d, x, y); break;
                default: a.slwi(d, x, rng.Below(31) + 1); break;
            }
        };
        const uint32_t ops = 4 + rng.Below(20);
        for (uint32_t k = 0; k < ops; ++k) {
            const uint32_t pick = rng.Below(12);
            if (pick < 5) {
                alu();
            } else if (pick == 5) {
                a.rlwinm(r12, reg(), 2, 20, 29);
                a.stwx(reg(), r30, r12);
            } else if (pick == 6) {
                a.rlwinm(r12, reg(), 2, 20, 29);
                a.lwzx(reg(), r30, r12);
            } else if (pick == 7 && i + 1 < fns) {
                a.blTo(kRandFns + (i + 1 + rng.Below(fns - i - 1)) * 0x400);
            } else if (pick == 8 && i + 1 < fns) {
                a.LoadImm(r12, kRandTable + 4 * (i + 1 + rng.Below(fns - i - 1)));
                a.lwz(r12, 0, r12);
                a.mtctr(r12);
                a.bctrl();
            } else if (pick == 9) {
                const int skip = a.Label();
                a.cmpw(rng.Below(8), reg(), reg());
                a.blt(skip, 0);
                alu();
                alu();
                a.Bind(skip);
            } else if (pick == 10) {
                const int loop = a.Label();
                a.li(r31, static_cast<int32_t>(1 + rng.Below(4)));
                a.Bind(loop);
                alu();
                alu();
                a.addi(r31, r31, -1);
                a.cmpwi(0, r31, 0);
                a.bne(loop);
            } else {
                a.cmplwi(1, reg(), rng.Below(1000));
            }
        }
        Epilogue(a);
        a.Finish();
        m.Load(a);
    }
}
}  // namespace

TEST(Runtime_RandomCallGraphs) {
    ForBothModes([](Mode mode) {
        auto m = Machine::Create(mode);
        for (uint64_t seed = 1; seed <= 60; ++seed) {
            Rng rng(poyo_test::Seed() ^ (seed * 0x9E3779B97F4A7C15ull));
            m->engine->InvalidateRange(kRandFns, 0x10000);
            LoadRandomProgram(*m, rng, 2 + rng.Below(8));
            State init = NewState();
            for (uint32_t r = 3; r <= 11; ++r) init.gpr[r] = rng.Next();
            for (int run = 0; run < 2; ++run) {  // the second run is served by the code cache
                const bool before = poyo_test::CurrentFailed();
                CallAndCompare(*m, init, kRandFns, ExitKind::Returned, kRandData, 0x1000);
                if (!before && poyo_test::CurrentFailed()) {
                    std::fprintf(stderr, "  seed %llu run %d\n", static_cast<unsigned long long>(seed), run);
                    return;
                }
            }
        }
    });
}

TEST(Runtime_InvalidateCallerOnStack) {
    // The callee patches the word right after its call site in the caller: when it returns, the caller's region is
    // invalid (validity byte / IR frame check) and execution continues at the return pc from the new code.
    ForBothModes([](Mode mode) {
        auto m = Machine::Create(mode);
        constexpr uint32_t kP = 0x80006000u;
        m->Load(StoreFn(kP));
        Asm a(kCode);
        Prologue(a);
        a.li(r3, 1);
        a.LoadImm(r4, 0);  // patched below with the address of `after`
        a.LoadImm(r5, LiR3(5));
        a.blTo(kP);
        const int after = a.Label();
        a.Bind(after);
        a.li(r3, 2);
        a.addi(r3, r3, 10);
        Epilogue(a);
        a.Finish();
        // r4 = address of `after` (words 5 and 6 are the lis / ori of LoadImm(r4)).
        Asm fixed(kCode);
        Prologue(fixed);
        fixed.li(r3, 1);
        fixed.LoadImm(r4, a.Address(after));
        fixed.LoadImm(r5, LiR3(5));
        fixed.blTo(kP);
        fixed.li(r3, 2);
        fixed.addi(r3, r3, 10);
        Epilogue(fixed);
        fixed.Finish();
        m->Load(fixed);
        const State s = CallAndCompare(*m, NewState(), kCode, ExitKind::Returned, kCode, 0x80);
        CHECK_EQ(s.gpr[3], 15u);
        // Run again: the patched word stays (li r3, 5 is idempotent), now from fresh regions.
        CHECK_EQ(CallR3(*m, kCode), 15u);
    });
}

// Small-leaf inlining (frontend.h) under the runtime: the callee's words are the caller's code (a store to them drops
// the caller), a store by an inlined callee into the caller's own later code is seen (the check after the copy), and
// the callee is not compiled as a region of its own.
TEST(Runtime_InlinedCalleeInvalidation) {
    ForBothModes([](Mode mode) {
        auto m = Machine::Create(mode);
        constexpr uint32_t kF = 0x80005000u, kP = 0x80006000u;
        m->Load(ConstFn(kF, 1));
        m->Load(StoreFn(kP));
        Asm main(kCode);
        Prologue(main);
        main.blTo(kF);
        Epilogue(main);
        main.Finish();
        m->Load(main);
        CHECK_EQ(CallR3(*m, kCode), 1u);
        CHECK_EQ(Regions(*m), 1u);  // F was inlined: no region of its own
        const uint64_t invalidated = m->stats().invalidated;
        State s = NewState();
        s.gpr[4] = kF;
        s.gpr[5] = LiR3(2);
        CHECK(m->engine->Call(s, kP).kind == ExitKind::Returned);  // a guest store into F's first word
        CHECK(m->stats().invalidated > invalidated);                 // drops the caller
        CHECK_EQ(CallR3(*m, kCode), 2u);
        m->engine->Write(kF, "\x38\x60\x00\x03", 4);                  // a host write too
        CHECK_EQ(CallR3(*m, kCode), 3u);

        // An inlined callee storing into its caller's next instruction: the caller continues with the new code.
        Asm c(kCode + 0x200);
        Prologue(c);
        const uint32_t site = kCode + 0x200 + 4 * 5 + 4 * 4 + 4;  // the word after `bl P` (see below)
        c.LoadImm(r4, site);           // 2 words
        c.LoadImm(r5, LiR3(9));        // 2 words
        c.blTo(kP);
        c.li(r3, 4);                   // patched to li r3, 9 by P
        Epilogue(c);
        c.Finish();
        m->Load(c);
        CallAndCompare(*m, NewState(), kCode + 0x200, ExitKind::Returned, kCode + 0x200, 0x100);
        CHECK_EQ(CallR3(*m, kCode + 0x200), 9u);
    });
}

// Monomorphic inline cache for CallIndirect (bctrl) and ExitIndirect (bctr): monomorphic hits, polymorphic switching,
// code invalidation clearing cached targets, SetHook / SetLeafHook / ClearHook overriding cached targets, and
// unfetchable targets.
TEST(Runtime_IndirectBranchIc) {
    ForBothModes([](Mode mode) {
        auto m = Machine::Create(mode);
        constexpr uint32_t kCalleeA = 0x80005000u;
        constexpr uint32_t kCalleeB = 0x80005100u;
        constexpr uint32_t kCalleeC = 0x80005200u;
        constexpr uint32_t kCallInd = 0x80006000u;
        constexpr uint32_t kExitInd = 0x80006100u;

        m->Load(ConstFn(kCalleeA, 11));
        m->Load(ConstFn(kCalleeB, 22));
        m->Load(ConstFn(kCalleeC, 33));

        // kCallInd(r3 = target): mtctr r3; bctrl; blr
        {
            Asm a(kCallInd);
            Prologue(a);
            a.mtctr(r3);
            a.bctrl();
            Epilogue(a);
            a.Finish();
            m->Load(a);
        }
        // kExitInd(r3 = target): mtctr r3; bctr (tail-calls target)
        {
            Asm a(kExitInd);
            a.mtctr(r3);
            a.bctr();
            a.Finish();
            m->Load(a);
        }

        auto callSite = [&](uint32_t site, uint32_t target) -> uint32_t {
            State s = NewState();
            s.gpr[3] = target;
            const RunResult r = m->engine->Call(s, site);
            CHECK(r.kind == ExitKind::Returned);
            return s.gpr[3];
        };

        // 1. Monomorphic hits + polymorphic switching on both bctrl and bctr.
        for (uint32_t site : {kCallInd, kExitInd}) {
            for (int i = 0; i < 4; ++i) CHECK_EQ(callSite(site, kCalleeA), 11u);
            CHECK_EQ(callSite(site, kCalleeB), 22u);
            CHECK_EQ(callSite(site, kCalleeB), 22u);
            CHECK_EQ(callSite(site, kCalleeC), 33u);
            CHECK_EQ(callSite(site, kCalleeA), 11u);
        }

        // 2. Host write / invalidation of a cached IC target must invalidate the IC.
        const uint32_t patchBe = poyo::Bswap32(LiR3(77));
        m->engine->Write(kCalleeA, &patchBe, 4);
        CHECK_EQ(callSite(kCallInd, kCalleeA), 77u);
        CHECK_EQ(callSite(kExitInd, kCalleeA), 77u);

        // 3. SetHook / SetLeafHook / ClearHook on an IC-cached target must override and restore cleanly.
        int hookCalls = 0;
        auto hookFn = [](State& s, void* u) noexcept -> poyo::HookResult {
            ++*static_cast<int*>(u);
            s.gpr[3] = 99u;
            return poyo::HookResult::Return;
        };
        m->engine->SetHook(kCalleeA, hookFn, &hookCalls);
        CHECK_EQ(callSite(kCallInd, kCalleeA), 99u);
        CHECK_EQ(callSite(kExitInd, kCalleeA), 99u);
        CHECK_EQ(hookCalls, 2);

        m->engine->SetLeafHook(kCalleeA, hookFn, &hookCalls);
        CHECK_EQ(callSite(kCallInd, kCalleeA), 99u);
        CHECK_EQ(callSite(kExitInd, kCalleeA), 99u);
        CHECK_EQ(hookCalls, 4);

        m->engine->ClearHook(kCalleeA);
        CHECK_EQ(callSite(kCallInd, kCalleeA), 77u);
        CHECK_EQ(callSite(kExitInd, kCalleeA), 77u);

        // 4. Unfetchable target leaves as Invalid without corrupting the IC.
        for (uint32_t site : {kCallInd, kExitInd}) {
            State s = NewState();
            s.gpr[3] = 0xC0005000u;
            CHECK(m->engine->Call(s, site).kind == ExitKind::Invalid);
            CHECK_EQ(callSite(site, kCalleeB), 22u);
        }
    });
}
