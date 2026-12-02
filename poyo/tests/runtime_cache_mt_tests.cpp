// Precompile concurrency (also run under the x64-tsan preset): Precompile + host invalidation racing with running
// guest code, and engine destruction while workers are active.
#include "runtime_cache_test_util.h"

#include <atomic>
#include <thread>
#include <vector>

using namespace rt_test;
using namespace cache_test;
using poyo::State;

namespace {

uint32_t ProgramOrg(int i) { return 0x80100000u + 0x10000u * static_cast<uint32_t>(i); }
uint32_t ProgramData(int i) { return 0x80800000u + 0x10000u * static_cast<uint32_t>(i); }

}  // namespace

TEST(RuntimeCacheMt_PrecompileWhileRunning) {
    // A guest thread keeps calling program 0 while this thread precompiles programs 1..N (and program 0 itself)
    // and rewrites program 1's helper constant through host writes (invalidating precompiled / live regions).
    for (Mode mode : {Mode::Native, Mode::Ir}) {
        auto m = Machine::Create(mode, PrecompileOptions(3));
        constexpr int kPrograms = 6;
        for (int i = 0; i < kPrograms; ++i) {
            m->Load(SumMain(ProgramOrg(i), ProgramData(i)));
            m->Load(SumHelper(ProgramOrg(i), i));
        }
        std::atomic<bool> done{false};
        std::atomic<int> wrong{0};
        std::thread guest([&] {
            for (int r = 0; r < 300 && !done.load(); ++r) {
                State s = NewState();
                s.gpr[1] = 0x80E00000u;
                s.gpr[3] = 8;
                m->engine->Call(s, ProgramOrg(0));
                if (s.gpr[3] != SumExpected(8, 0)) wrong.fetch_add(1);
            }
        });
        std::vector<uint32_t> pcs;
        for (int i = 0; i < kPrograms; ++i) {
            pcs.push_back(ProgramOrg(i));
            pcs.push_back(ProgramOrg(i) + 0x400);
        }
        for (int round = 0; round < 20; ++round) {
            m->engine->Precompile(pcs.data(), pcs.size(), (round & 1) != 0);
            // Helper of program 1: `addi r3, r3, k` is its fourth word; k alternates.
            const int32_t k = 1 + (round & 1) * 100;
            const uint32_t be = poyo::Bswap32(interp_test::DForm(Opcode::Addi, 3, 3, k));
            m->engine->Write(ProgramOrg(1) + 0x400 + 12, &be, 4);  // under the engine lock: race-free
            if (round % 4 == 3) m->engine->WaitForPrecompile();
        }
        m->engine->WaitForPrecompile();
        const int32_t k = 1 + (19 & 1) * 100;
        done.store(true);
        guest.join();
        CHECK_EQ(wrong.load(), 0);
        CHECK_EQ(CallR3(*m->engine, ProgramOrg(1), 6), SumExpected(6, k));
        for (int i = 2; i < kPrograms; ++i) CHECK_EQ(CallR3(*m->engine, ProgramOrg(i), 6), SumExpected(6, i));
    }
}

TEST(RuntimeCacheMt_EngineDestroyedWhilePrecompiling) {
    // Destruction cleanly stops the workers and drops queued work.
    for (int rep = 0; rep < 5; ++rep) {
        auto m = Machine::Create(Mode::Native, PrecompileOptions(4));
        std::vector<uint32_t> pcs;
        for (int i = 0; i < 6; ++i) {
            m->Load(SumMain(ProgramOrg(i), ProgramData(i)));
            m->Load(SumHelper(ProgramOrg(i), i));
            pcs.push_back(ProgramOrg(i));
            pcs.push_back(ProgramOrg(i) + 0x400);
        }
        m->engine->Precompile(pcs.data(), pcs.size());
        m.reset();
    }
}
