// Multi-threaded runtime test (run under the x64-tsan preset too): two guest threads on two host threads run their
// own code (one of them patching its own function through guest stores between calls) while a third thread keeps
// invalidating both threads' code and occasionally flushing everything. Every result is checked; both modes.
#include "runtime_test_util.h"

#include <atomic>
#include <thread>

using namespace rt_test;
using poyo::ExitKind;
using poyo::RunResult;
using poyo::State;

namespace {

constexpr uint32_t kCodeA = 0x80020000u, kFnA = 0x80021000u, kDataA = 0x80400000u;
constexpr uint32_t kCodeB = 0x80030000u, kFnB = 0x80031000u, kDataB = 0x80500000u;
constexpr uint32_t kStackA = 0x80E00000u, kStackB = 0x80D00000u;

uint32_t LiR3(int32_t value) { return interp_test::DForm(Opcode::Addi, 3, 0, value); }

// main(r3 = n): r4 = f(); loop n times accumulating i * f-ish values into r3, storing partial sums to data; then
// stores (r3 + 1) as `li r3, k` into f's first word when r6 != 0 (thread A's self-modification).
Asm Program(uint32_t at, uint32_t fn, uint32_t data) {
    Asm a(at);
    const int loop = a.Label(), noPatch = a.Label();
    a.stwu(r1, -16, r1);
    a.mflr(r0);
    a.stw(r0, 20, r1);
    a.stw(r31, 12, r1);
    a.mr(r31, r3);
    a.blTo(fn);  // r3 = f()
    a.mr(r7, r3);
    a.li(r3, 0);
    a.mtctr(r31);
    a.LoadImm(r8, data);
    a.li(r9, 0);
    a.Bind(loop);
    a.addi(r9, r9, 1);
    a.mullw(r10, r9, r7);
    a.add(r3, r3, r10);
    a.slwi(r11, r9, 2);
    a.stwx(r3, r8, r11);
    a.bdnz(loop);
    a.cmpwi(0, r6, 0);
    a.beq(noPatch);
    a.LoadImm(r4, fn);
    a.stw(r6, 0, r4);  // the new first word of f
    a.Bind(noPatch);
    a.lwz(r31, 12, r1);
    a.lwz(r0, 20, r1);
    a.mtlr(r0);
    a.addi(r1, r1, 16);
    a.blr();
    a.Finish();
    return a;
}

Asm ConstFn(uint32_t at, int32_t value) {
    Asm a(at);
    a.li(r3, value);
    a.blr();
    a.Finish();
    return a;
}

uint32_t Expected(uint32_t n, uint32_t f) {
    uint32_t sum = 0;
    for (uint32_t i = 1; i <= n; ++i) sum += i * f;
    return sum;
}

}  // namespace

TEST(Runtime_ThreadsWithConcurrentInvalidation) {
    ForBothModes([](Mode mode) {
        auto m = Machine::Create(mode);
        m->Load(Program(kCodeA, kFnA, kDataA));
        m->Load(ConstFn(kFnA, 1));
        m->Load(Program(kCodeB, kFnB, kDataB));
        m->Load(ConstFn(kFnB, 7));

        constexpr int kIters = 300;
        std::atomic<int> running{2};
        std::atomic<int> failures{0};

        std::thread a([&] {
            int value = 1;
            for (int i = 0; i < kIters; ++i) {
                State s = NewState();
                s.gpr[1] = kStackA;
                s.gpr[3] = 50 + (i & 15);
                const int next = (value % 200) + 1;
                s.gpr[6] = LiR3(next);  // patch f for the next iteration
                const RunResult r = m->engine->Call(s, kCodeA);
                if (r.kind != ExitKind::Returned || s.gpr[3] != Expected(50 + (i & 15), value)) {
                    if (failures.fetch_add(1) < 5)
                        std::fprintf(stderr, "thread A iteration %d: kind %d r3 %u expected %u\n", i,
                                     static_cast<int>(r.kind), s.gpr[3], Expected(50 + (i & 15), value));
                }
                value = next;
            }
            running.fetch_sub(1);
        });
        std::thread b([&] {
            for (int i = 0; i < kIters; ++i) {
                State s = NewState();
                s.gpr[1] = kStackB;
                s.gpr[3] = 40 + (i & 7);
                s.gpr[6] = 0;
                const RunResult r = m->engine->Call(s, kCodeB);
                if (r.kind != ExitKind::Returned || s.gpr[3] != Expected(40 + (i & 7), 7)) {
                    if (failures.fetch_add(1) < 5)
                        std::fprintf(stderr, "thread B iteration %d: kind %d r3 %u\n", i, static_cast<int>(r.kind),
                                     s.gpr[3]);
                }
            }
            running.fetch_sub(1);
        });
        std::thread c([&] {
            uint32_t n = 0;
            while (running.load() > 0) {
                m->engine->InvalidateRange(kCodeA, 0x100);
                m->engine->InvalidateRange(kCodeB + 0x20, 4);
                m->engine->InvalidateRange(kFnB, 8);
                if (++n % 64 == 0) m->engine->Flush();
                std::this_thread::yield();
            }
        });
        a.join();
        b.join();
        c.join();
        CHECK_EQ(failures.load(), 0);
        const auto st = m->stats();
        CHECK(st.invalidated > 0);
        CHECK(st.nativeRegions + st.irRegions > 4);
        std::fprintf(stderr, "  %s: %llu regions built, %llu invalidated, %llu reclaims\n", ModeName(mode),
                     static_cast<unsigned long long>(st.nativeRegions + st.irRegions),
                     static_cast<unsigned long long>(st.invalidated), static_cast<unsigned long long>(st.reclaims));
    });
}

TEST(Runtime_PrecompileAndConcurrentCalls) {
    auto m = Machine::Create(Mode::Native);
    if (!m->native) return;

    constexpr uint32_t kEntry = 0x80040000u;
    constexpr uint32_t kTail = 0x80060000u;
    {
        Asm a(kEntry);
        a.addi(r3, r3, 10);
        a.bTo(kTail);
        a.Finish();
        m->Load(a);
    }
    {
        Asm a(kTail);
        a.addi(r3, r3, 32);
        a.blr();
        a.Finish();
        m->Load(a);
    }

    // Queue a batch of valid functions concurrently with foreground calls exercising lock-free DriveLookup + activeMu_.
    constexpr uint32_t kBgBase = 0x80080000u;
    std::vector<uint32_t> bgPcs;
    for (uint32_t i = 0; i < 64; ++i) {
        const uint32_t pc = kBgBase + i * 16u;
        m->Load(ConstFn(pc, static_cast<int32_t>(i + 1)));
        bgPcs.push_back(pc);
    }
    m->engine->Precompile(bgPcs.data(), bgPcs.size());
    const uint32_t entryPcs[2] = {kEntry, kTail};
    m->engine->Precompile(entryPcs, 2);

    std::atomic<int> failures{0};
    std::thread caller([&] {
        for (int i = 0; i < 200; ++i) {
            State s = NewState();
            s.gpr[3] = static_cast<uint32_t>(i);
            const RunResult r = m->engine->Call(s, kEntry);
            if (r.kind != ExitKind::Returned || s.gpr[3] != static_cast<uint32_t>(i + 42)) failures.fetch_add(1);
        }
    });
    caller.join();
    m->engine->WaitForPrecompile();
    CHECK_EQ(failures.load(), 0);
    const auto stats = m->engine->GetCompileStats();
    CHECK(stats.precompiled > 0);
}
