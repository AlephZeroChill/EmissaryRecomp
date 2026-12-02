// Precompile and in-RAM staged portable records on synthetic code: background precompilation, concurrent host writes,
// 128-bit hash validation and stale staged eviction, two-lane hot precompile, and DrainExecutedPcs.
#include "runtime_cache_test_util.h"

#include <algorithm>
#include <vector>

using namespace rt_test;
using namespace cache_test;
using poyo::CompileStats;
using poyo::EngineOptions;
using poyo::ExitKind;
using poyo::State;

namespace {

constexpr uint32_t kOrg = 0x80010000u, kData = 0x80400000u;
constexpr uint32_t kF = 0x80020000u;

void LoadSum(Machine& m, int32_t k = 7) {
    m.Load(SumMain(kOrg, kData));
    m.Load(SumHelper(kOrg, k));
}

}  // namespace

TEST(RuntimeCache_Precompile) {
    for (Mode mode : {Mode::Native, Mode::Ir}) {
        auto m = Machine::Create(mode, PrecompileOptions(2));
        LoadSum(*m);
        const uint32_t pcs[] = {kOrg, kOrg + 0x400};
        m->engine->Precompile(pcs, 2);
        m->engine->WaitForPrecompile();
        const CompileStats s0 = m->engine->GetCompileStats();
        CHECK_EQ(s0.precompiled, 2u);
        const auto before = m->stats();
        CHECK_EQ(CallR3(*m->engine, kOrg, 30), SumExpected(30, 7));
        const auto after = m->stats();
        // Everything the call reached was precompiled.
        CHECK_EQ(after.nativeRegions, before.nativeRegions);
        CHECK_EQ(after.irRegions, before.irRegions);
        // Again: already present.
        m->engine->Precompile(pcs, 2);
        m->engine->WaitForPrecompile();
        CHECK_EQ(m->engine->GetCompileStats().precompileSkipped, 2u);
    }
}

TEST(RuntimeCache_PrecompileThenModify) {
    // Host writes racing with Precompile: whatever order they land in, the final code is the written one.
    for (Mode mode : {Mode::Native, Mode::Ir}) {
        auto m = Machine::Create(mode, PrecompileOptions(2));
        for (int i = 0; i < 60; ++i) {
            const uint32_t pc = kF + 0x100u * static_cast<uint32_t>(i & 7);
            const uint32_t w0[2] = {poyo::Bswap32(LiR3(i)), poyo::Bswap32(interp_test::kBlr)};
            m->engine->Write(pc, w0, sizeof w0);
            m->engine->Precompile(&pc, 1);
            if (i & 1) m->engine->WaitForPrecompile();
            const uint32_t w1[2] = {poyo::Bswap32(LiR3(i + 1000)), poyo::Bswap32(interp_test::kBlr)};
            m->engine->Write(pc, w1, sizeof w1);
            m->engine->WaitForPrecompile();
            CHECK_EQ(CallR3(*m->engine, pc, 0), static_cast<uint32_t>(i + 1000));
        }
    }
}

TEST(RuntimeCache_NoDiskHashStagedAndHotLane) {
    // Worker-staged records validate via 128-bit codeHash/codeHash2. Re-precompiling after guest memory is patched
    // evicts the stale staged record and stages the fresh code.
    EngineOptions o = PrecompileOptions(2);
    o.precompileTruncatedExits = true;
    auto m = Machine::Create(Mode::Native, o);
    if (!m->native) return;
    LoadSum(*m);
    const uint32_t pcs[] = {kOrg, kOrg + 0x400};
    m->engine->Precompile(pcs, 2, /*highPriority=*/true);
    m->engine->WaitForPrecompile();
    CHECK_EQ(m->engine->GetCompileStats().precompiled, 2u);

    // Patch kOrg + 0x400 before executing it (while it is still only in staged_).
    m->Load(SumHelper(kOrg, 100));
    const uint32_t single = kOrg + 0x400;
    m->engine->Precompile(&single, 1, /*highPriority=*/true);
    m->engine->WaitForPrecompile();
    const auto before = m->stats();
    // kOrg + 0x400 was re-precompiled (stale staged record evicted) and runs directly from staged with no recompile.
    CHECK_EQ(CallR3(*m->engine, kOrg + 0x400, 5), 115u);
    CHECK_EQ(m->stats().nativeRegions, before.nativeRegions);
    // kOrg inlined the old SumHelper; its 128-bit codeHash/codeHash2 detects the patch and recompiles fresh code.
    CHECK_EQ(CallR3(*m->engine, kOrg, 30), SumExpected(30, 100));
    CHECK_EQ(m->stats().nativeRegions, before.nativeRegions + 1u);

    // DrainExecutedPcs reports newly installed/executed entry PCs and clears the buffer.
    std::vector<uint32_t> executed;
    CHECK(m->engine->DrainExecutedPcs(executed) >= 2u);
    CHECK(std::find(executed.begin(), executed.end(), kOrg) != executed.end());
    CHECK(std::find(executed.begin(), executed.end(), kOrg + 0x400) != executed.end());
    std::vector<uint32_t> again;
    CHECK_EQ(m->engine->DrainExecutedPcs(again), 0u);
}
