// Code reclamation while compiled frames exist on host stacks (jit_abi.h "Reclamation"): guest fibers on real host
// fibers (ucontext on glibc, a small context switch where the C library has none (musl), Windows fibers) suspended
// inside hooks while another fiber flushes or fills the code arena and keeps running; nested activations; a frame
// left pointing at the stale-return stub by an earlier reclaim under newer frames; several host threads stopped by
// the handshake (run under TSan too); and the pause time with many suspended activations.
#include "harness.h"
#include "runtime_test_util.h"

#include "poyopc/engine.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#elif defined(__GLIBC__)
#include <ucontext.h>
#endif

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define POYO_FIBER_ASAN 1
#endif
#if __has_feature(thread_sanitizer)
#define POYO_FIBER_TSAN 1
#endif
#endif
#if defined(POYO_FIBER_ASAN)
#include <sanitizer/common_interface_defs.h>
#endif
#if defined(POYO_FIBER_TSAN)
#include <sanitizer/tsan_interface.h>
#endif

using namespace rt_test;
using poyopc::Engine;
using poyopc::EngineOptions;
using poyopc::ExitKind;
using poyopc::HookResult;
using poyopc::RunResult;
using poyopc::State;

// ---------------------------------------------------------------------------------------------------------------
// Host fibers for the tests (one host thread at a time).

#if !defined(_WIN32) && !defined(__GLIBC__)
#if defined(__aarch64__)
// void poyo_test_fiber_switch(void** saveSp, void* loadSp): saves the AAPCS64 callee-saved registers on this stack,
// stores sp, switches to loadSp and restores from there. A new fiber's first switch "returns" into
// poyo_test_fiber_entry with x19 = fn, x20 = arg.
extern "C" void poyo_test_fiber_switch(void** saveSp, void* loadSp);
extern "C" void poyo_test_fiber_entry();
asm(R"(
    .text
    .balign 16
    .global poyo_test_fiber_switch
    .type poyo_test_fiber_switch, %function
poyo_test_fiber_switch:
    sub sp, sp, #160
    stp x19, x20, [sp, #0]
    stp x21, x22, [sp, #16]
    stp x23, x24, [sp, #32]
    stp x25, x26, [sp, #48]
    stp x27, x28, [sp, #64]
    stp x29, x30, [sp, #80]
    stp d8, d9, [sp, #96]
    stp d10, d11, [sp, #112]
    stp d12, d13, [sp, #128]
    stp d14, d15, [sp, #144]
    mov x2, sp
    str x2, [x0]
    mov sp, x1
    ldp x19, x20, [sp, #0]
    ldp x21, x22, [sp, #16]
    ldp x23, x24, [sp, #32]
    ldp x25, x26, [sp, #48]
    ldp x27, x28, [sp, #64]
    ldp x29, x30, [sp, #80]
    ldp d8, d9, [sp, #96]
    ldp d10, d11, [sp, #112]
    ldp d12, d13, [sp, #128]
    ldp d14, d15, [sp, #144]
    add sp, sp, #160
    ret
    .global poyo_test_fiber_entry
    .type poyo_test_fiber_entry, %function
poyo_test_fiber_entry:
    mov x0, x20
    blr x19
    brk #0
)");
#define POYO_FIBER_ASM 1
#else
#error "no fiber implementation for this host"
#endif
#endif

namespace {

struct Fiber {
#if defined(_WIN32)
    void* handle = nullptr;
#elif defined(POYO_FIBER_ASM)
    void* sp = nullptr;
#else
    ucontext_t ctx;
#endif
    void (*fn)(void*) = nullptr;
    void* arg = nullptr;
    std::unique_ptr<uint8_t[]> stack;
    size_t stackBytes = 0;
#if defined(POYO_FIBER_ASAN)
    void* fake = nullptr;
    const void* bottom = nullptr;
    size_t size = 0;
#endif
#if defined(POYO_FIBER_TSAN)
    void* tsan = nullptr;
#endif
};

Fiber* g_current = nullptr;
Fiber* g_switcher = nullptr;  // the fiber that switched last (ASan learns the main fiber's stack from it)

#if defined(_WIN32)
void WINAPI FiberMain(void* p) {
    Fiber* f = static_cast<Fiber*>(p);
    f->fn(f->arg);
    std::abort();  // fibers switch away for good at their end
}
#elif !defined(POYO_FIBER_ASM)
void FiberMain(unsigned lo, unsigned hi) {
    Fiber* f = reinterpret_cast<Fiber*>((static_cast<uintptr_t>(hi) << 32) | lo);
#if defined(POYO_FIBER_ASAN)
    __sanitizer_finish_switch_fiber(nullptr, &g_switcher->bottom, &g_switcher->size);
#endif
    f->fn(f->arg);
    std::abort();
}
#else
void FiberMainAsm(void* p) {
    Fiber* f = static_cast<Fiber*>(p);
    f->fn(f->arg);
    std::abort();
}
#endif

// The calling thread as a fiber.
void InitMainFiber(Fiber& f) {
#if defined(_WIN32)
    f.handle = ConvertThreadToFiber(nullptr);
    if (!f.handle) f.handle = GetCurrentFiber();
#endif
#if defined(POYO_FIBER_TSAN)
    f.tsan = __tsan_get_current_fiber();
#endif
    g_current = &f;
}

void MakeFiber(Fiber& f, void (*fn)(void*), void* arg, size_t stackBytes = 4u << 20) {
    f.fn = fn;
    f.arg = arg;
    f.stackBytes = stackBytes;
#if defined(_WIN32)
    f.handle = CreateFiber(stackBytes, &FiberMain, &f);
#else
    f.stack.reset(new uint8_t[stackBytes]);
#if defined(POYO_FIBER_ASM)
    uintptr_t top = (reinterpret_cast<uintptr_t>(f.stack.get()) + stackBytes) & ~uintptr_t{15};
    top -= 160;
    auto* frame = reinterpret_cast<uint64_t*>(top);
    std::memset(frame, 0, 160);
    frame[0] = reinterpret_cast<uint64_t>(&FiberMainAsm);  // x19
    frame[1] = reinterpret_cast<uint64_t>(&f);              // x20
    frame[11] = reinterpret_cast<uint64_t>(&poyo_test_fiber_entry);  // x30
    f.sp = reinterpret_cast<void*>(top);
#else
    getcontext(&f.ctx);
    f.ctx.uc_stack.ss_sp = f.stack.get();
    f.ctx.uc_stack.ss_size = stackBytes;
    f.ctx.uc_link = nullptr;
    const uintptr_t p = reinterpret_cast<uintptr_t>(&f);
    makecontext(&f.ctx, reinterpret_cast<void (*)()>(&FiberMain), 2, static_cast<unsigned>(p),
                static_cast<unsigned>(p >> 32));
#endif
#endif
#if defined(POYO_FIBER_ASAN)
    f.bottom = f.stack.get();
    f.size = stackBytes;
#endif
#if defined(POYO_FIBER_TSAN)
    f.tsan = __tsan_create_fiber(0);
#endif
}

void SwitchTo(Fiber& to) {
    Fiber* from = g_current;
    g_current = &to;
    g_switcher = from;
#if defined(POYO_FIBER_TSAN)
    __tsan_switch_to_fiber(to.tsan, 0);
#endif
#if defined(POYO_FIBER_ASAN)
    __sanitizer_start_switch_fiber(&from->fake, to.bottom, to.size);
#endif
#if defined(_WIN32)
    SwitchToFiber(to.handle);
#elif defined(POYO_FIBER_ASM)
    poyo_test_fiber_switch(&from->sp, to.sp);
#else
    swapcontext(&from->ctx, &to.ctx);
#endif
#if defined(POYO_FIBER_ASAN)
    Fiber* by = g_switcher;  // whoever switched back to us
    __sanitizer_finish_switch_fiber(from->fake, &by->bottom, &by->size);
#endif
}

// ---------------------------------------------------------------------------------------------------------------
// Guest code

constexpr uint32_t kF = 0x80040000u;      // F: frame; bl G; addi r3, r3, 1; frame; blr
constexpr uint32_t kG = 0x80041000u;      // G: frame; bl H1; addi r3, r3, 10; bl H2; addi r3, r3, 100; frame; blr
constexpr uint32_t kH1 = 0x80042000u;     // hooked (guest code: blr)
constexpr uint32_t kH2 = 0x80042100u;     // hooked
constexpr uint32_t kN = 0x80042200u;      // hooked: a nested activation of kK
constexpr uint32_t kK = 0x80043000u;      // K: frame; bl H1; addi r3, r3, 1000; frame; blr
constexpr uint32_t kFl = 0x80042300u;     // hooked: Flush
constexpr uint32_t kChurn = 0x80050000u;  // churn(): frame; bl FL?; bl c0 .. c(n-1); frame; blr
constexpr uint32_t kLeaves = 0x80060000u; // c_i: mflr r0; mtlr r0; addi r3, r3, 1; blr (not inlinable: writes LR)
constexpr uint32_t kLeafCount = 400;

void Frame(Asm& a) {
    a.stwu(r1, -16, r1);
    a.mflr(r0);
    a.stw(r0, 20, r1);
}
void Unframe(Asm& a) {
    a.lwz(r0, 20, r1);
    a.mtlr(r0);
    a.addi(r1, r1, 16);
    a.blr();
}

void LoadGuest(Machine& m, bool g2, bool nested) {
    Asm f(kF);
    Frame(f);
    f.blTo(nested ? kN : kG);
    f.addi(r3, r3, 1);
    Unframe(f);
    f.Finish();
    m.Load(f);
    Asm g(kG);
    Frame(g);
    g.blTo(kH1);
    g.addi(r3, r3, 10);
    if (g2) g.blTo(kH2);
    g.addi(r3, r3, 100);
    Unframe(g);
    g.Finish();
    m.Load(g);
    for (uint32_t pc : {kH1, kH2, kN, kFl}) {
        Asm h(pc);
        h.blr();
        h.Finish();
        m.Load(h);
    }
    Asm k(kK);
    Frame(k);
    k.blTo(kG);
    k.addi(r3, r3, 1000);
    Unframe(k);
    k.Finish();
    m.Load(k);
    for (uint32_t i = 0; i < kLeafCount; ++i) {
        Asm c(kLeaves + 0x40 * i);
        c.mflr(r0);
        c.mtlr(r0);
        c.addi(r3, r3, 1);
        c.blr();
        c.Finish();
        m.Load(c);
    }
}

// churn: optional Flush hook, then calls `count` leaves starting at `first` (fresh code over the dropped one).
void LoadChurn(Machine& m, bool flush, uint32_t first, uint32_t count) {
    Asm a(kChurn);
    Frame(a);
    if (flush) a.blTo(kFl);
    for (uint32_t i = 0; i < count; ++i) a.blTo(kLeaves + 0x40 * ((first + i) % kLeafCount));
    Unframe(a);
    a.Finish();
    m.Load(a);
}

// ---------------------------------------------------------------------------------------------------------------
// The scenario: fiber A runs F (G, H1 ...); hooks on H1 / H2 switch to fiber B, which runs churn (flushing or filling
// the arena) and switches back.

struct World {
    Machine* m = nullptr;
    Fiber main, a, b;
    State sa, sb;
    RunResult ra;
    int switches = 0;      // A -> B switches so far
    int bRuns = 0;
    bool flush = true;
    uint32_t churnLeaves = 64;
    uint64_t stopsBefore = 0;
    bool aDone = false;
    std::vector<uint64_t> framesAtSwitch;  // EngineStats::framesRewritten when B switches back
};
World* g_world = nullptr;

HookResult SwitchHook(State& s, void*) noexcept {
    World& w = *g_world;
    ++w.switches;
    s.gpr[3] += 0x10000;
    SwitchTo(w.b);
    return HookResult::Return;
}
HookResult FlushHook(State&, void*) noexcept {
    g_world->m->engine->Flush();
    return HookResult::Return;
}
HookResult NestedHook(State& s, void*) noexcept {
    // A nested activation on the same State: K -> G -> H1 (switches to B) ...
    const uint32_t lr = s.lr;
    const RunResult r = g_world->m->engine->Call(s, kK);
    s.lr = lr;
    return r.kind == ExitKind::Returned ? HookResult::Return : HookResult::Exit;
}

void FiberA(void*) {
    World& w = *g_world;
    w.sa = NewState();
    w.ra = w.m->engine->Call(w.sa, kF);
    w.aDone = true;
    SwitchTo(w.main);
}

void FiberB(void*) {
    World& w = *g_world;
    for (;;) {
        // Fresh code each time (different leaves), so the arena's reused bytes differ from what A's frames ran.
        // Without a flush: rewrite and rerun churn (a new region each time) until the arena filled up once.
        const uint64_t stops = w.m->stats().worldStops;
        for (uint32_t round = 0; round < 64; ++round) {
            LoadChurn(*w.m, w.flush, static_cast<uint32_t>(w.bRuns) * 37u + round, w.churnLeaves);
            w.sb = NewState();
            w.sb.gpr[1] = kStackTop - 0x80000;  // its own guest stack: A's frames hold saved LRs
            const RunResult r = w.m->engine->Call(w.sb, kChurn);
            CHECK(r.kind == ExitKind::Returned);
            CHECK_EQ(w.sb.gpr[3], w.churnLeaves);
            if (w.flush || !w.m->native || w.m->stats().worldStops != stops) break;
        }
        ++w.bRuns;
        w.framesAtSwitch.push_back(w.m->stats().framesRewritten);
        SwitchTo(w.a);
    }
}

// Runs the scenario; returns A's r3.
uint32_t RunScenario(Machine& m, bool flush, bool g2, bool nested, uint32_t churnLeaves) {
    World w;
    w.m = &m;
    w.flush = flush;
    w.churnLeaves = churnLeaves;
    g_world = &w;
    LoadGuest(m, g2, nested);
    m.engine->SetHook(kH1, &SwitchHook, nullptr);
    m.engine->SetHook(kH2, &SwitchHook, nullptr);
    m.engine->SetHook(kN, &NestedHook, nullptr);
    m.engine->SetHook(kFl, &FlushHook, nullptr);
    InitMainFiber(w.main);
    MakeFiber(w.a, &FiberA, nullptr);
    MakeFiber(w.b, &FiberB, nullptr);
    // Warm up: compile F, G (and K) once so A's frames point into compiled code when it is suspended.
    {
        m.engine->ClearHook(kH1);
        m.engine->ClearHook(kH2);
        State s = NewState();
        m.engine->Call(s, kF);
        m.engine->SetHook(kH1, &SwitchHook, nullptr);
        m.engine->SetHook(kH2, &SwitchHook, nullptr);
    }
    w.stopsBefore = m.stats().worldStops;
    SwitchTo(w.a);
    CHECK(w.aDone);
    CHECK(w.ra.kind == ExitKind::Returned);
    CHECK_EQ(w.switches, w.bRuns);
    g_world = nullptr;
    return w.sa.gpr[3];
}

}  // namespace

TEST(RuntimeReclaim_FiberFlushWhileSuspended) {
    ForBothModes([](Mode mode) {
        auto m = Machine::Create(mode);
        const uint32_t r3 = RunScenario(*m, true, false, false, 64);
        CHECK_EQ(r3, 0x10000u + 10u + 100u + 1u);
        const auto st = m->stats();
        CHECK(st.reclaims >= 1);
        if (m->native) {
            CHECK(st.worldStops >= 1);
            CHECK(st.framesRewritten >= 2);  // F's frame (host return into F) and G's call of H1
        }
    });
}

TEST(RuntimeReclaim_FiberArenaFullWhileSuspended) {
    ForBothModes([](Mode mode) {
        EngineOptions o;
        o.codeBytes = 64u << 10;  // B's churn fills it several times over
        auto m = Machine::Create(mode, o);
        const uint32_t r3 = RunScenario(*m, false, false, false, kLeafCount);
        CHECK_EQ(r3, 0x10000u + 10u + 100u + 1u);
        if (m->native) {
            const auto st = m->stats();
            CHECK(st.worldStops >= 1);
            CHECK(st.framesRewritten >= 2);
            std::fprintf(stderr, "  arena full: %llu world stops, %llu frames rewritten\n",
                         static_cast<unsigned long long>(st.worldStops),
                         static_cast<unsigned long long>(st.framesRewritten));
        }
    });
}

TEST(RuntimeReclaim_FiberTwoReclaimsStaleFrameInTheMiddle) {
    // A is suspended twice (H1, then H2 from G's re-compiled continuation): the first reclaim leaves F's frame on the
    // stale-return stub; at the second, newer frames above it point into the new arena and are rewritten, F's stays.
    ForBothModes([](Mode mode) {
        auto m = Machine::Create(mode);
        const uint32_t r3 = RunScenario(*m, true, true, false, 64);
        CHECK_EQ(r3, 0x20000u + 10u + 100u + 1u);
        if (m->native) CHECK(m->stats().worldStops >= 2);
    });
}

TEST(RuntimeReclaim_FiberNestedActivations) {
    // F -> N (hook: a nested Call of K on the same State) -> K -> G -> H1 (switch to B): the outer activation's
    // frames (F) and the inner one's (K, G) are both suspended across B's flushes.
    ForBothModes([](Mode mode) {
        auto m = Machine::Create(mode);
        const uint32_t r3 = RunScenario(*m, true, true, true, 64);
        CHECK_EQ(r3, 0x20000u + 10u + 100u + 1000u + 1u);
        if (m->native) {
            const auto st = m->stats();
            CHECK(st.worldStops >= 2);
            CHECK(st.framesRewritten >= 4);
        }
    });
}

// ---------------------------------------------------------------------------------------------------------------
// Host threads: each runs guest loops through many regions while another thread flushes, and the arena is small
// enough to fill; every reclaim must stop all of them at a boundary first.

namespace {
constexpr uint32_t kLoop = 0x80070000u;  // loop(r31 = n): n times call 16 leaves; r3 += 16 each
HookResult YieldHook(State&, void*) noexcept {
    std::this_thread::yield();
    return HookResult::Return;
}
}  // namespace

TEST(RuntimeReclaim_ThreadsHandshake) {
    ForBothModes([](Mode mode) {
        EngineOptions o;
        o.codeBytes = 64u << 10;
        auto m = Machine::Create(mode, o);
        LoadGuest(*m, false, false);
        constexpr uint32_t kThreads = 4;
        constexpr uint32_t kIters = 40;
        constexpr uint32_t kHy = 0x80042400u;
        {
            Asm h(kHy);
            h.blr();
            h.Finish();
            m->Load(h);
        }
        m->engine->SetHook(kHy, &YieldHook, nullptr);
        for (uint32_t t = 0; t < kThreads; ++t) {
            Asm a(kLoop + 0x1000 * t);
            const int loop = a.Label();
            Frame(a);
            a.li(r30, 0);
            a.Bind(loop);
            for (uint32_t i = 0; i < 16; ++i) a.blTo(kLeaves + 0x40 * ((t * 53 + i * 7) % kLeafCount));
            a.blTo(kHy);
            a.addi(r30, r30, 1);
            a.cmpw(0, r30, r31);
            a.blt(loop);
            Unframe(a);
            a.Finish();
            m->Load(a);
        }
        std::atomic<bool> stop{false};
        std::atomic<uint32_t> bad{0};
        std::vector<std::thread> threads;
        for (uint32_t t = 0; t < kThreads; ++t) {
            threads.emplace_back([&, t, mode] {
                const uint32_t rounds = mode == Mode::Native ? 20 : 4;  // IR mode rebuilds everything per flush
                for (uint32_t round = 0; round < rounds; ++round) {
                    State s = NewState();
                    s.gpr[1] = kStackTop - 0x10000 * t;  // a guest stack per thread
                    s.gpr[31] = kIters;
                    const RunResult r = m->engine->Call(s, kLoop + 0x1000 * t);
                    if (r.kind != ExitKind::Returned || s.gpr[3] != 16 * kIters) bad.fetch_add(1);
                }
            });
        }
        std::thread flusher([&] {
            while (!stop.load(std::memory_order_acquire)) {
                m->engine->Flush();
                std::this_thread::sleep_for(std::chrono::microseconds(mode == Mode::Native ? 200 : 2000));
            }
        });
        for (std::thread& t : threads) t.join();
        stop.store(true, std::memory_order_release);
        flusher.join();
        CHECK_EQ(bad.load(), 0u);
        const auto st = m->stats();
        CHECK(st.reclaims >= 1);
        std::fprintf(stderr, "  %s: %llu reclaims, %llu world stops, %llu frames rewritten, max pause %.1f us\n",
                     ModeName(mode), static_cast<unsigned long long>(st.reclaims),
                     static_cast<unsigned long long>(st.worldStops),
                     static_cast<unsigned long long>(st.framesRewritten), st.maxWorldStopNs / 1000.0);
    });
}

// ---------------------------------------------------------------------------------------------------------------
// Pause time: N fibers suspended in a hook, each with D guest frames, then one Flush + lookup.

namespace {
constexpr uint32_t kDeep = 0x80080000u;  // deep(r3 = depth): frame; if r3 > 0 { r3 -= 1; bl deep }; else bl H; ...
struct PauseWorld {
    Machine* m = nullptr;
    Fiber main;
    std::vector<Fiber> fibers;
    std::vector<State> states;
    uint32_t next = 0;
    uint32_t done = 0;
};
PauseWorld* g_pause = nullptr;
HookResult ParkHook(State&, void*) noexcept {
    SwitchTo(g_pause->main);
    return HookResult::Return;
}
void PauseFiber(void* arg) {
    PauseWorld& w = *g_pause;
    const size_t i = reinterpret_cast<uintptr_t>(arg);
    w.states[i] = NewState();
    w.states[i].gpr[3] = 32;
    w.states[i].gpr[1] = kStackTop - 0x10000 * static_cast<uint32_t>(i);
    const RunResult r = w.m->engine->Call(w.states[i], kDeep);
    CHECK(r.kind == ExitKind::Returned);
    ++w.done;
    SwitchTo(w.main);
}
}  // namespace

TEST(RuntimeReclaim_PauseTime) {
    auto m = Machine::Create(Mode::Native);
    if (!m->native) return;
    LoadGuest(*m, false, false);
    {
        Asm a(kDeep);
        const int leaf = a.Label();
        Frame(a);
        a.cmpwi(0, r3, 0);
        a.beq(leaf);
        a.addi(r3, r3, -1);
        a.blTo(kDeep);
        Unframe(a);
        a.Bind(leaf);
        a.blTo(kH1);
        Unframe(a);
        a.Finish();
        m->Load(a);
    }
    m->engine->SetHook(kH1, &ParkHook, nullptr);
    for (const uint32_t n : {1u, 16u, 64u}) {
        PauseWorld w;
        w.m = m.get();
        g_pause = &w;
        InitMainFiber(w.main);
        w.fibers.resize(n);
        w.states.resize(n);
        for (uint32_t i = 0; i < n; ++i)
            MakeFiber(w.fibers[i], &PauseFiber, reinterpret_cast<void*>(uintptr_t{i}), 1u << 20);
        for (uint32_t i = 0; i < n; ++i) SwitchTo(w.fibers[i]);  // each parks in the hook with 34 frames
        const uint64_t before = m->stats().framesRewritten;
        m->engine->Flush();
        State s = NewState();
        s.gpr[1] = kStackTop - 0x800000;
        LoadChurn(*m, false, 0, 1);
        m->engine->Call(s, kChurn);  // its first lookup reclaims
        const auto st = m->stats();
        std::fprintf(stderr, "  %u suspended activations: %llu frames rewritten, pause %.1f us\n", n,
                     static_cast<unsigned long long>(st.framesRewritten - before), st.lastWorldStopNs / 1000.0);
        CHECK(st.framesRewritten - before >= uint64_t{33} * n);
        for (uint32_t i = 0; i < n; ++i) SwitchTo(w.fibers[i]);  // each returns through its rewritten frames
        CHECK_EQ(w.done, n);
        g_pause = nullptr;
    }
}
