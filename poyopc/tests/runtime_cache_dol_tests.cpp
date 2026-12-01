// Disk cache, Precompile and DiscoverRegion on Brawl's main.dol (read from Disc/ at run time, skipped without it; no
// retail byte is stored anywhere but the local cache directories these tests create and delete).
//   - DiscoverRegion == BuildRegion (hash, ranges, words) for every function entry, default and shrunk options;
//   - execution round trip: functions on synthetic inputs under the reference interpreter, an engine compiling and
//     persisting (cold), and a fresh engine running only code loaded from that cache (warm): same state and memory;
//   - placement invariance: the same region compiled on demand (engine arena) and by a Precompile worker (scratch
//     arena) gives byte-identical portable records;
//   - measurements (printed): cold Precompile of every entry (1 and N threads), cache size, warm load of every entry,
//     first-execution latency with and without a warm cache.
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
using namespace poyopc;
using Clock = std::chrono::steady_clock;

namespace {

double Ms(Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double, std::milli>(b - a).count(); }

#if defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define POYO_SLOW_BUILD 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__) || !defined(NDEBUG) || \
    !defined(POYO_HOST_X64) || defined(_WIN32)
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
            rec.words = shape.words;
            const bool match = rt::RecordMatches(bus, rec);
            const auto t3 = Clock::now();
            if (variant == 0) {
                discoverMs += Ms(t0, t1);
                buildMs += Ms(t1, t2);
                compareMs += Ms(t2, t3);
                words += shape.words.size();
            }
            bool same = shape.contentHash == f.contentHash && shape.code.size() == f.code.size() && match;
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

TEST(RuntimeCacheDol_ExecutionRoundTrip) {
    MainDol dol;
    if (!dol.Load()) return;
    if (!Machine::Create(Mode::Native)->native) return;
    TempDir dir;
    std::string error;
    auto ref = GuestMemory::Create(&error);
    if (!PrepareFresh(*ref, dol, nullptr)) {
        std::fprintf(stderr, "  (no readable guard on this host: execution round trip skipped)\n");
        return;
    }
    const Bus refBus = ref->MakeBus();
    const std::vector<uint32_t> all = loader::DolFunctionEntries(*ref, dol.image);
    const std::vector<uint32_t> fns = Sample(all, EnvU64("POYO_CACHE_DOL_FUNCTIONS", 300));

    // Pass 1: reference + cold engine (compiles, persists).
    auto cold = Engine::Create(CacheOptions(dir.path(), 1), &error);
    REQUIRE(cold != nullptr);
    REQUIRE(Prepare(cold->memory(), dol, cold.get()));
    std::vector<int> ran(fns.size(), 0);
    std::vector<Outcome> outcomes(fns.size());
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
        FillScratch(cold->memory(), cold.get(), pc);
        State cs = Inputs(pc, poyo_test::Seed());
        const RunResult r = cold->Call(cs, pc);
        outcomes[i] = {cs, r.kind, MemHash(cold->memory())};
        ran[i] = 1;
        Restore(cold->memory(), cold.get());
        std::string diff;
        rs.lr = cs.lr;  // the reference ran with LR = sentinel too; Call restores nothing else
        if (r.kind != KindOf(reason) || !SameState(rs, cs, &diff) || refHash != outcomes[i].memHash) {
            CHECK_MSG(false, "%08x: cold engine != interpreter: %s", pc, diff.c_str());
            if (++failures >= 5) break;
        }
        ++compared;
    }
    cold->FlushDiskCache();
    const CompileStats cs = cold->GetCompileStats();
    CHECK_EQ(cs.unportable, 0u);
    cold.reset();

    // Pass 2: a fresh engine on the warm cache runs the same functions.
    auto warm = Engine::Create(CacheOptions(dir.path(), 1), &error);
    REQUIRE(warm != nullptr);
    REQUIRE(Prepare(warm->memory(), dol, warm.get()));
    for (size_t i = 0; i < fns.size() && failures < 5; ++i) {
        if (!ran[i]) continue;
        const uint32_t pc = fns[i];
        FillScratch(warm->memory(), warm.get(), pc);
        State ws = Inputs(pc, poyo_test::Seed());
        const RunResult r = warm->Call(ws, pc);
        const uint64_t h = MemHash(warm->memory());
        Restore(warm->memory(), warm.get());
        std::string diff;
        if (r.kind != outcomes[i].kind || !SameState(outcomes[i].state, ws, &diff, true) || h != outcomes[i].memHash) {
            CHECK_MSG(false, "%08x: warm engine != cold engine: %s", pc, diff.c_str());
            ++failures;
        }
    }
    const CompileStats ws = warm->GetCompileStats();
    std::fprintf(stderr,
                 "  main.dol round trip: %" PRIu64 " functions compared (%" PRIu64 " skipped: no return within 20k "
                 "instructions); cold engine compiled %" PRIu64 " regions; warm engine loaded %" PRIu64
                 ", compiled %" PRIu64 ", rejected %" PRIu64 "\n",
                 compared, skipped, cs.compiled, ws.diskLoaded, ws.compiled, ws.diskRejected);
    CHECK(ws.diskLoaded > 0);
    CHECK_EQ(ws.compiled, 0u);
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

TEST(RuntimeCacheDol_PlacementInvariance) {
    // The same regions persisted by on-demand compiles in the engine's arena (in another order, so at other offsets,
    // after other code) and by Precompile workers in their scratch arenas: identical portable records.
    MainDol dol;
    if (!dol.Load()) return;
    if (!Machine::Create(Mode::Native)->native) return;
    const std::vector<uint32_t> pcs = Returning(dol, Entries(dol), 1, 3000, 120, 23);
    if (pcs.empty()) return;  // no readable guard on this host
    TempDir a, b;
    std::string error;
    {
        auto e = Engine::Create(CacheOptions(a.path(), 3), &error);
        LoadInto(*e, dol);
        e->Precompile(pcs.data(), pcs.size());
        e->WaitForPrecompile();
        e->FlushDiskCache();
    }
    uint64_t compared = 0;
    auto e = Engine::Create(CacheOptions(b.path(), 1), &error);
    REQUIRE(PrepareFresh(e->memory(), dol, e.get()));
    for (auto it = pcs.rbegin(); it != pcs.rend(); ++it) CallFresh(*e, *it);
    e->FlushDiskCache();
    auto rawB = OpenRaw(*e);
    const std::filesystem::path pb(rt::DiskCacheDirectory(*e));
    auto rawA = rt::DiskCache::Open(a.path(), pb.filename().string(), rt::DiskCacheFingerprint(*e), nullptr);
    REQUIRE(rawA != nullptr);
    REQUIRE(rawB != nullptr);
    for (uint32_t pc : pcs) {
        std::vector<rt::DiskCache::Entry> ca, cb;
        rawA->Candidates(pc, ca);
        rawB->Candidates(pc, cb);
        for (const auto& x : ca)
            for (const auto& y : cb) {
                if (x.requestHash != y.requestHash) continue;
                std::vector<uint8_t> ba, bb;
                REQUIRE(rawA->ReadBody(x, ba));
                REQUIRE(rawB->ReadBody(y, bb));
                CHECK_MSG(ba == bb, "%08x: on-demand and precompiled records differ", pc);
                ++compared;
            }
    }
    CHECK(compared >= pcs.size() / 2);
    std::fprintf(stderr, "  placement invariance: %" PRIu64 " regions compared\n", compared);
}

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
    TempDir d1, dn;
    struct Run {
        double precompileMs = 0, flushMs = 0;
        CompileStats stats;
    };
    const auto precompile = [&](const std::string& dir, uint32_t n) {
        Run r;
        auto e = Engine::Create(CacheOptions(dir, n), &error);
        LoadInto(*e, dol);
        const auto t0 = Clock::now();
        e->Precompile(pcs.data(), pcs.size());
        e->WaitForPrecompile();
        const auto t1 = Clock::now();
        e->FlushDiskCache();
        const auto t2 = Clock::now();
        r.precompileMs = Ms(t0, t1);
        r.flushMs = Ms(t1, t2);
        r.stats = e->GetCompileStats();
        return r;
    };
    const Run c1 = precompile(d1.path(), 1);
    const Run cn = precompile(dn.path(), threads);
    std::fprintf(stderr,
                 "  cold Precompile, 1 thread:  %.1f ms (%.1f us/region), %" PRIu64 " compiled, %" PRIu64
                 " unportable, %" PRIu64 " skipped; disk writer drained %.1f ms later\n",
                 c1.precompileMs, 1000 * c1.precompileMs / static_cast<double>(pcs.size()), c1.stats.compiled,
                 c1.stats.unportable, c1.stats.precompileSkipped, c1.flushMs);
    std::fprintf(stderr, "  cold Precompile, %u threads: %.1f ms (%.1fx), %" PRIu64 " compiled; drained %.1f ms later\n",
                 threads, cn.precompileMs, c1.precompileMs / cn.precompileMs, cn.stats.compiled, cn.flushMs);
    CHECK_EQ(c1.stats.compiled + c1.stats.precompileSkipped, pcs.size());
    const uint64_t bytes = DirBytes(dn.path());
    std::fprintf(stderr, "  cache size: %.2f MiB (%" PRIu64 " records, %.0f bytes/record)\n",
                 static_cast<double>(bytes) / (1 << 20), cn.stats.diskStored,
                 static_cast<double>(bytes) / static_cast<double>(cn.stats.diskStored ? cn.stats.diskStored : 1));

    // Warm: every entry from the disk cache, 1 and N threads.
    for (uint32_t n : {1u, threads}) {
        auto e = Engine::Create(CacheOptions(dn.path(), n), &error);
        LoadInto(*e, dol);
        const auto t0 = Clock::now();
        e->Precompile(pcs.data(), pcs.size());
        e->WaitForPrecompile();
        const auto t1 = Clock::now();
        const CompileStats s = e->GetCompileStats();
        std::fprintf(stderr,
                     "  warm load, %u thread%s: %.1f ms (%.1f us/region; %.1fx faster than compiling with as many "
                     "threads), %" PRIu64 " loaded, %" PRIu64 " compiled\n",
                     n, n == 1 ? "" : "s", Ms(t0, t1), 1000 * Ms(t0, t1) / static_cast<double>(pcs.size()),
                     (n == 1 ? c1.precompileMs : cn.precompileMs) / Ms(t0, t1), s.diskLoaded, s.compiled);
        CHECK_EQ(s.compiled, 0u);
        CHECK_EQ(s.diskLoaded, cn.stats.compiled);
    }

    // First-execution latency: the first Call of functions that reach several regions, with no cache, with a warm
    // cache (loaded on demand) and after a warm Precompile.
    const std::vector<uint32_t> picks = Returning(dol, all, 300, 5000, 20, 37);
    const auto firstCalls = [&](Engine& e) {
        double total = 0;
        for (uint32_t pc : picks) {
            const auto t0 = Clock::now();
            CallFresh(e, pc);  // (the restore is a few microseconds of the measured time)
            total += Ms(t0, Clock::now());
        }
        return total / static_cast<double>(picks.empty() ? 1 : picks.size());
    };
    double none, warmDisk, pre;
    uint64_t regionsNone, loadedWarm;
    {
        auto e = Engine::Create(CacheOptions("", 1), &error);
        PrepareFresh(e->memory(), dol, e.get());
        none = firstCalls(*e);
        regionsNone = e->GetCompileStats().compiled;
    }
    {
        auto e = Engine::Create(CacheOptions(dn.path(), 1), &error);
        PrepareFresh(e->memory(), dol, e.get());
        warmDisk = firstCalls(*e);
        loadedWarm = e->GetCompileStats().diskLoaded;
    }
    {
        auto e = Engine::Create(CacheOptions(dn.path(), threads), &error);
        PrepareFresh(e->memory(), dol, e.get());
        e->Precompile(all.data(), all.size());
        e->WaitForPrecompile();
        pre = firstCalls(*e);
    }
    std::fprintf(stderr,
                 "  first execution (%zu functions, %.1f regions each on average): no cache %.3f ms, warm disk cache "
                 "%.3f ms (%.1f regions loaded each), after warm Precompile %.3f ms\n",
                 picks.size(), static_cast<double>(regionsNone) / static_cast<double>(picks.empty() ? 1 : picks.size()),
                 none, warmDisk, static_cast<double>(loadedWarm) / static_cast<double>(picks.empty() ? 1 : picks.size()),
                 pre);
}
