// Precompile and DiscoverRegion on Brawl's main.dol (read from Disc/ at run time, skipped without it).
//   - DiscoverRegion == BuildRegion (hash, ranges, words) for every function entry, default and shrunk options;
//   - execution round trip: functions on synthetic inputs under the reference interpreter and an engine running
//     precompiled code: same state and memory;
//   - measurements (printed): Precompile of every entry (1 and N threads), first-execution latency on-demand vs
//     precompiled.
// POYO_CACHE_DOL_FUNCTIONS (default 300) caps the executed functions, POYO_CACHE_BENCH_ENTRIES the benchmark's entries
// (default: all on native x86-64 release builds, 1500 under sanitizers / emulation).
#include "runtime_cache_test_util.h"

#include "base/hash.h"
#include "frontend/frontend.h"
#include "interp/interp.h"
#include "isa/fpenv.h"
#include "mem/layout.h"
#include "runtime/portable.h"

#include <chrono>
#include <cinttypes>
#include <thread>

#if !defined(_WIN32)
#include <sys/mman.h>
#endif

using namespace rt_test;
using namespace cache_test;
using namespace poyo;
using Clock = std::chrono::steady_clock;

namespace {

double Ms(Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double, std::milli>(b - a).count(); }

#if defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define POYO_SLOW_BUILD 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__) || !defined(NDEBUG) || \
    !POYO_HOST_X64 || defined(_WIN32)
#ifndef POYO_SLOW_BUILD
#define POYO_SLOW_BUILD 1
#endif
#endif
#ifdef POYO_SLOW_BUILD
constexpr uint64_t kDefaultBenchEntries = 1500;
#else
constexpr uint64_t kDefaultBenchEntries = 0;  // all
#endif

std::vector<uint32_t> Sample(const std::vector<uint32_t>& all, uint64_t want) {
    if (want == 0 || want >= all.size()) return all;
    std::vector<uint32_t> out;
    const double step = static_cast<double>(all.size()) / static_cast<double>(want);
    for (uint64_t i = 0; i < want; ++i) out.push_back(all[static_cast<size_t>(static_cast<double>(i) * step)]);
    return out;
}

void LoadInto(Engine& e, const MainDol& dol) { loader::LoadDol(e, dol.file.data(), dol.image); }


std::vector<uint32_t> Entries(const MainDol& dol) {
    std::string error;
    auto mem = GuestMemory::Create(&error);
    for (const loader::DolSection& s : dol.image.sections) mem->Write(s.address, dol.file.data() + s.fileOffset, s.size);
    return loader::DolFunctionEntries(*mem, dol.image);
}

}  // namespace

TEST(RuntimeCacheDol_DiscoverRegionEqualsBuildRegion) {
    MainDol dol;
    if (!dol.Load()) return;
    std::string error;
    auto mem = GuestMemory::Create(&error);
    REQUIRE(mem != nullptr);
    for (const loader::DolSection& s : dol.image.sections) mem->Write(s.address, dol.file.data() + s.fileOffset, s.size);
    const Bus bus = mem->MakeBus();
    const std::vector<uint32_t> entries = loader::DolFunctionEntries(*mem, dol.image);
    double discoverMs = 0, buildMs = 0, compareMs = 0;
    uint64_t words = 0, mismatches = 0;
    frontend::RegionOptions shrunk;
    shrunk.maxInstructions = 300;
    shrunk.maxBlocks = 24;
    shrunk.followWindow = 0x800;
    for (size_t i = 0; i < entries.size(); ++i) {
        const uint32_t pc = entries[i];
        for (int variant = 0; variant < (i % 7 == 0 ? 2 : 1); ++variant) {
            const frontend::RegionOptions opt = variant ? shrunk : frontend::RegionOptions{};
            frontend::RegionShape shape;
            ir::Function f;
            const auto t0 = Clock::now();
            REQUIRE(frontend::DiscoverRegion(bus, pc, opt, shape));
            const auto t1 = Clock::now();
            REQUIRE(frontend::BuildRegion(bus, pc, opt, f));
            const auto t2 = Clock::now();
            rt::RegionRecord rec;
            rec.entryPc = pc;
            rec.code = shape.code;
            rec.codeHash = rt::HashHostWords(shape.words, 0);
            rec.codeHash2 = rt::HashHostWords(shape.words, rt::kRecordHashSeed2);
            const bool match = rt::RecordMatches(bus, rec);
            const auto t3 = Clock::now();
            if (variant == 0) {
                discoverMs += Ms(t0, t1);
                buildMs += Ms(t1, t2);
                compareMs += Ms(t2, t3);
                words += shape.words.size();
            }
            bool same = shape.code.size() == f.code.size() && match;
            for (size_t k = 0; same && k < f.code.size(); ++k)
                same = shape.code[k].start == f.code[k].start && shape.code[k].end == f.code[k].end;
            if (!same && ++mismatches <= 5) CHECK_MSG(false, "%08x (variant %d): DiscoverRegion != BuildRegion", pc, variant);
        }
    }
    CHECK_EQ(mismatches, 0u);
    const double n = static_cast<double>(entries.size());
    std::fprintf(stderr,
                 "  main.dol: %zu regions, %" PRIu64 " words: DiscoverRegion %.2f us/region, BuildRegion %.2f us/region, "
                 "word comparison %.2f us/region\n",
                 entries.size(), words, 1000 * discoverMs / n, 1000 * buildMs / n, 1000 * compareMs / n);
}

namespace {

constexpr uint32_t kScratch = 0x81000000u, kScratchSize = 0x20000u, kStack = 0x81200000u;

struct Outcome {
    State state;
    ExitKind kind;
    uint64_t memHash;
};

std::vector<uint8_t>* g_pristine = nullptr;

// Puts back every 64-byte block a run dirtied (MEM1 from the loaded image, MEM2 and the locked cache to zero);
// `engine` (optional) drops code compiled from restored blocks.
void Restore(GuestMemory& m, Engine* engine) {
    uint8_t* dirty = m.DirtyMap();
    static const uint8_t kZero[64] = {};
    for (uint32_t i = 0; i < kDirtyMem1Bytes; ++i)
        if (dirty[i]) {
            m.Write(0x80000000u + 64 * i, g_pristine->data() + 64 * i, 64);
            if (engine) engine->InvalidateRange(0x80000000u + 64 * i, 64);
            dirty[i] = 0;
        }
    for (const layout::Bank& bank : {layout::kMem2, layout::kLockedCache}) {
        const uint32_t first = bank.windowOffset >> layout::kDirtyShift;
        for (uint32_t i = 0; i < (bank.size >> layout::kDirtyShift); ++i)
            if (dirty[first + i]) {
                m.Write(0x80000000u + bank.windowOffset + 64 * i, kZero, 64);
                if (engine) engine->InvalidateRange(0x80000000u + bank.windowOffset + 64 * i, 64);
                dirty[first + i] = 0;
            }
    }
}

bool Prepare(GuestMemory& m, const MainDol& dol, Engine* engine) {
#if defined(_WIN32)
    (void)m;
    return false;
#else
    // A multi-byte access to the window's last bytes reads zeros instead of faulting (synthetic inputs).
    if (mprotect(m.base() + layout::kWindowSize, layout::kGuardSize, PROT_READ) != 0) return false;
    m.Fill(0x80000000u, 0, layout::kMem1.size);
    m.Fill(0x90000000u, 0, layout::kMem2.size);
    m.Fill(0xA0000000u, 0, layout::kLockedCache.size);
    for (const loader::DolSection& s : dol.image.sections) m.Write(s.address, dol.file.data() + s.fileOffset, s.size);
    if (engine) engine->InvalidateRange(0x80000000u, layout::kMem1.size);
    std::memset(m.DirtyMap(), 0, layout::kDirtySize - 64 * 1024);
    return true;
#endif
}

// Prepare + the pristine MEM1 image Restore puts back (computed once).
bool PrepareFresh(GuestMemory& m, const MainDol& dol, Engine* engine) {
    if (!Prepare(m, dol, engine)) return false;
    if (!g_pristine) {
        g_pristine = new std::vector<uint8_t>(layout::kMem1.size);
        m.Read(0x80000000u, g_pristine->data(), layout::kMem1.size);
    }
    return true;
}

State Inputs(uint32_t pc, uint64_t seed) {
    uint64_t x = seed ^ (uint64_t{pc} * 0x9E3779B97F4A7C15ull);
    const auto next = [&] {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        return x;
    };
    State s{};
    for (uint32_t r = 0; r < 32; ++r)
        s.gpr[r] = (next() & 1) ? kScratch + 4 * static_cast<uint32_t>(next() % (kScratchSize / 8))
                                : static_cast<uint32_t>(next() % 0x100);
    for (uint32_t r = 0; r < 32; ++r) {
        const double v = static_cast<double>(static_cast<int64_t>(next() % 2001) - 1000) / 8.0;
        uint64_t bits;
        std::memcpy(&bits, &v, 8);
        s.fpr[r].ps0 = s.fpr[r].ps1 = bits;
    }
    s.gpr[1] = kStack;
    s.ctr = static_cast<uint32_t>(next() % 16);
    return s;
}

void FillScratch(GuestMemory& m, Engine* engine, uint32_t pc) {
    std::vector<uint8_t> bytes(kScratchSize);
    uint64_t x = 0xC0FFEEull ^ pc;
    for (uint32_t k = 0; k < kScratchSize; k += 4) {
        x = x * 6364136223846793005ull + 1442695040888963407ull;
        const uint32_t v = (x >> 60) < 5 ? kScratch + 4 * static_cast<uint32_t>((x >> 20) % (kScratchSize / 8))
                                         : static_cast<uint32_t>((x >> 33) % 64);
        for (int j = 0; j < 4; ++j) bytes[k + j] = static_cast<uint8_t>(v >> (24 - 8 * j));
    }
    m.Write(kScratch, bytes.data(), kScratchSize);
    if (engine) engine->InvalidateRange(kScratch, kScratchSize);
}

uint64_t MemHash(const GuestMemory& m) {
    std::vector<uint8_t> a(kScratchSize + 0x4100);
    m.Read(kScratch, a.data(), kScratchSize);
    m.Read(kStack - 0x4000, a.data() + kScratchSize, 0x4100);
    return Hash64(a.data(), a.size());
}

ExitKind KindOf(ir::ExitReason r) {
    switch (r) {
        case ir::ExitReason::Syscall: return ExitKind::Syscall;
        case ir::ExitReason::Rfi: return ExitKind::Rfi;
        case ir::ExitReason::Trap: return ExitKind::Trap;
        case ir::ExitReason::Invalid: return ExitKind::Invalid;
        default: return ExitKind::Returned;
    }
}

}  // namespace

TEST(RuntimeCacheDol_PrecompileRoundTrip) {
    MainDol dol;
    if (!dol.Load()) return;
    if (!Machine::Create(Mode::Native)->native) return;
    std::string error;
    auto ref = GuestMemory::Create(&error);
    if (!PrepareFresh(*ref, dol, nullptr)) {
        std::fprintf(stderr, "  (no readable guard on this host: execution round trip skipped)\n");
        return;
    }
    const Bus refBus = ref->MakeBus();
    const std::vector<uint32_t> all = loader::DolFunctionEntries(*ref, dol.image);
    const std::vector<uint32_t> fns = Sample(all, EnvU64("POYO_CACHE_DOL_FUNCTIONS", 300));

    // Precompile all sampled main.dol entries on worker threads, then execute each from staged records and verify
    // bit-exact state and memory parity against the interpreter.
    auto eng = Engine::Create(PrecompileOptions(2), &error);
    REQUIRE(eng != nullptr);
    REQUIRE(Prepare(eng->memory(), dol, eng.get()));
    eng->Precompile(fns.data(), fns.size());
    eng->WaitForPrecompile();
    const CompileStats preStats = eng->GetCompileStats();
    CHECK(preStats.precompiled > 0);

    uint64_t compared = 0, skipped = 0, failures = 0;
    for (size_t i = 0; i < fns.size(); ++i) {
        const uint32_t pc = fns[i];
        FillScratch(*ref, nullptr, pc);
        State rs = Inputs(pc, poyo_test::Seed());
        rs.lr = kSentinel;
        rs.pc = pc;
        ir::ExitReason reason;
        {
            isa::FpEnvScope fp(rs.fpscr);
            reason = interp::Run(rs, refBus, kSentinel, 20000);
        }
        const bool finished = reason != ir::ExitReason::None || rs.pc == kSentinel;
        const uint64_t refHash = MemHash(*ref);
        Restore(*ref, nullptr);
        if (!finished) {
            ++skipped;
            continue;
        }
        FillScratch(eng->memory(), eng.get(), pc);
        State cs = Inputs(pc, poyo_test::Seed());
        const RunResult r = eng->Call(cs, pc);
        const uint64_t memHash = MemHash(eng->memory());
        Restore(eng->memory(), eng.get());
        std::string diff;
        rs.lr = cs.lr;  // the reference ran with LR = sentinel too; Call restores nothing else
        if (r.kind != KindOf(reason) || !SameState(rs, cs, &diff) || refHash != memHash) {
            CHECK_MSG(false, "%08x: precompiled engine != interpreter: %s", pc, diff.c_str());
            if (++failures >= 5) break;
        }
        ++compared;
    }
    const CompileStats afterStats = eng->GetCompileStats();
    std::fprintf(stderr,
                 "  main.dol precompile round trip: %" PRIu64 " functions compared (%" PRIu64 " skipped: no return "
                 "within 20k instructions); %" PRIu64 " precompiled, %" PRIu64 " total compiled\n",
                 compared, skipped, preStats.precompiled, afterStats.compiled);
    CHECK(compared > 0);
}

namespace {

// Entries that return within maxInsns instructions (and run at least minInsns) on zero inputs, every `stride`-th tried.
std::vector<uint32_t> Returning(const MainDol& dol, const std::vector<uint32_t>& all, uint64_t minInsns,
                                uint64_t maxInsns, size_t count, size_t stride) {
    std::string error;
    auto probe = GuestMemory::Create(&error);
    std::vector<uint32_t> picks;
    if (!PrepareFresh(*probe, dol, nullptr)) return picks;
    const Bus bus = probe->MakeBus();
    for (size_t i = 0; i < all.size() && picks.size() < count; i += stride) {
        State s = NewState();
        s.gpr[1] = 0x81700000u;
        s.lr = kSentinel;
        s.pc = all[i];
        uint64_t executed = 0;
        ir::ExitReason r;
        {
            isa::FpEnvScope fp(s.fpscr);
            r = interp::Run(s, bus, kSentinel, maxInsns, &executed);
        }
        if (r == ir::ExitReason::None && s.pc == kSentinel && executed >= minInsns) picks.push_back(all[i]);
        Restore(*probe, nullptr);
    }
    return picks;
}

// Calls pc on an engine prepared with PrepareFresh, then puts its memory back (so every call starts from the image
// the picks were chosen on).
void CallFresh(Engine& e, uint32_t pc) {
    State s = NewState();
    s.gpr[1] = 0x81700000u;
    e.Call(s, pc);
    Restore(e.memory(), &e);
}

}  // namespace

TEST(RuntimeCacheDol_Measurements) {
    MainDol dol;
    if (!dol.Load()) return;
    if (!Machine::Create(Mode::Native)->native) return;
    const std::vector<uint32_t> all = Entries(dol);
    const std::vector<uint32_t> pcs = Sample(all, EnvU64("POYO_CACHE_BENCH_ENTRIES", kDefaultBenchEntries));
    const uint32_t hw = std::thread::hardware_concurrency();
    const uint32_t threads = static_cast<uint32_t>(EnvU64("POYO_CACHE_BENCH_THREADS", hw > 1 ? std::min(hw - 1, 16u) : 1));
    std::string error;
    std::fprintf(stderr, "  main.dol measurements: %zu of %zu entries, %u worker threads for the parallel runs\n",
                 pcs.size(), all.size(), threads);
    struct Run {
        double precompileMs = 0;
        CompileStats stats;
    };
    const auto precompile = [&](uint32_t n) {
        Run r;
        auto e = Engine::Create(PrecompileOptions(n), &error);
        LoadInto(*e, dol);
        const auto t0 = Clock::now();
        e->Precompile(pcs.data(), pcs.size());
        e->WaitForPrecompile();
        const auto t1 = Clock::now();
        r.precompileMs = Ms(t0, t1);
        r.stats = e->GetCompileStats();
        return r;
    };
    const Run c1 = precompile(1);
    const Run cn = precompile(threads);
    std::fprintf(stderr,
                 "  Precompile, 1 thread:  %.1f ms (%.1f us/region), %" PRIu64 " compiled, %" PRIu64 " skipped\n",
                 c1.precompileMs, 1000 * c1.precompileMs / static_cast<double>(pcs.size()), c1.stats.compiled,
                 c1.stats.precompileSkipped);
    std::fprintf(stderr, "  Precompile, %u threads: %.1f ms (%.1fx), %" PRIu64 " compiled\n",
                 threads, cn.precompileMs, c1.precompileMs / cn.precompileMs, cn.stats.compiled);
    CHECK_EQ(c1.stats.compiled + c1.stats.precompileSkipped, pcs.size());

    // First-execution latency: the first Call of functions that reach several regions, on-demand vs after Precompile.
    const std::vector<uint32_t> picks = Returning(dol, all, 300, 5000, 20, 37);
    const auto firstCalls = [&](Engine& e) {
        double total = 0;
        for (uint32_t pc : picks) {
            const auto t0 = Clock::now();
            CallFresh(e, pc);
            total += Ms(t0, Clock::now());
        }
        return total / static_cast<double>(picks.empty() ? 1 : picks.size());
    };
    double none, pre;
    uint64_t regionsNone;
    {
        auto e = Engine::Create(PrecompileOptions(1), &error);
        PrepareFresh(e->memory(), dol, e.get());
        none = firstCalls(*e);
        regionsNone = e->GetCompileStats().compiled;
    }
    {
        auto e = Engine::Create(PrecompileOptions(threads), &error);
        PrepareFresh(e->memory(), dol, e.get());
        e->Precompile(all.data(), all.size());
        e->WaitForPrecompile();
        pre = firstCalls(*e);
    }
    std::fprintf(stderr,
                 "  first execution (%zu functions, %.1f regions each on average): on-demand %.3f ms, "
                 "after Precompile %.3f ms\n",
                 picks.size(), static_cast<double>(regionsNone) / static_cast<double>(picks.empty() ? 1 : picks.size()),
                 none, pre);
}
