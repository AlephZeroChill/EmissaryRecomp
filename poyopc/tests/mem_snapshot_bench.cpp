// SnapshotStore timing over the real layout (default ranges: 1,839,104 granules). Each "update" is a distance-4
// rollback as in netplay: the current frame's writes, Restore(newest - 4), then five frames of writes + Save. Dirty
// volumes from 0 (pure scan) to 20,000 granules per frame, with warm caches and (POYO_BENCH_FULL=1) with the caches
// flushed by a 96 MiB sweep before every timed call. Patterns:
//   working-set: 85% of a frame's granules from a fixed set (game state rewritten every frame, in 1 KiB runs), 15%
//                anywhere (the realistic case: a distance-4 restore then touches ~1.6x a frame's volume);
//   1KiB-runs / scattered: every frame a fresh random set (worst case: a restore touches ~4.5x a frame's volume).
// Prints a table; fails only if a restore reports nothing to do when it must.
#include "harness.h"
#include "mem_test_util.h"

#include "mem/dirty_scan.h"
#include "mem/guest_memory.h"
#include "mem/snapshot.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

using poyopc::GuestMemory;
using poyopc::SnapshotStore;
namespace layout = poyopc::layout;

namespace {

using Clock = std::chrono::steady_clock;
double Ms(Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double, std::milli>(b - a).count(); }

struct Sweeper {
    std::vector<uint8_t> buffer = std::vector<uint8_t>(96u << 20, 1);
    volatile uint64_t sink = 0;
    void Run() {
        uint64_t s = 0;
        for (size_t i = 0; i < buffer.size(); i += 64) s += buffer[i]++;
        sink = sink + s;
    }
};

enum class Pattern { WorkingSet, Runs, Scattered };
const char* Name(Pattern p) {
    return p == Pattern::WorkingSet ? "work-set" : p == Pattern::Runs ? "1KiB-runs" : "scattered";
}

constexpr uint32_t kMem1Granules = 0x02000000u / 64, kMem2Granules = 0x04000000u / 64;

// A store to granule g (of MEM1 + MEM2's first 64 MiB): change a word, mark the dirty byte.
void Touch(GuestMemory& memory, uint32_t g) {
    if (g >= kMem1Granules + kMem2Granules) g %= kMem1Granules;
    const uint32_t o = g < kMem1Granules ? g * 64 : 0x10000000u + (g - kMem1Granules) * 64;
    uint32_t v;
    std::memcpy(&v, memory.base() + o + 8, 4);
    v += 0x9E3779B9u;
    std::memcpy(memory.base() + o + 8, &v, 4);
    memory.DirtyMap()[o >> 6] = 1;
}

// Dirties `count` granules in the given pattern. `hot` is the working set (run starts).
void Dirty(GuestMemory& memory, mem_test::Rng& rng, uint32_t count, Pattern pattern, const std::vector<uint32_t>& hot) {
    uint32_t done = 0;
    if (pattern == Pattern::WorkingSet) {
        const uint32_t fromHot = count * 85 / 100;
        for (uint32_t i = 0; done < fromHot; ++i)
            for (uint32_t k = 0; k < 16 && done < fromHot; ++k, ++done) Touch(memory, hot[i % hot.size()] + k);
    }
    while (done < count) {
        const uint32_t pick = rng.Below(kMem1Granules + kMem2Granules);
        const uint32_t run = pattern == Pattern::Scattered ? 1 : std::min<uint32_t>(16, count - done);
        for (uint32_t k = 0; k < run; ++k) Touch(memory, pick + k);
        done += run;
    }
}

struct Result {
    double saveMean = 0, saveP95 = 0, restoreMean = 0, restoreP95 = 0;
    uint64_t flagged = 0, restored = 0;
};

double Mean(const std::vector<double>& v) {
    double s = 0;
    for (double x : v) s += x;
    return v.empty() ? 0 : s / static_cast<double>(v.size());
}
double P95(std::vector<double> v) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, v.size() * 95 / 100)];
}

Result Run(GuestMemory& memory, SnapshotStore& store, uint32_t volume, Pattern pattern, bool cold, int updates,
           Sweeper* sweeper) {
    mem_test::Rng rng(poyo_test::Seed() + volume + static_cast<uint32_t>(pattern) * 7);
    std::vector<uint32_t> hot;
    for (uint32_t i = 0; i < volume / 16 + 1; ++i) hot.push_back(rng.Below(kMem1Granules + kMem2Granules));
    int64_t frame = store.NewestFrame() + 1;
    for (int i = 0; i < 20; ++i) {  // fill the ring at this volume
        Dirty(memory, rng, volume, pattern, hot);
        store.Save(frame++);
    }
    std::vector<double> saves, restores;
    Result result;
    for (int u = 0; u < updates; ++u) {
        Dirty(memory, rng, volume / 2, pattern, hot);  // the current frame's writes so far
        if (cold) sweeper->Run();
        auto t0 = Clock::now();
        store.Restore(store.NewestFrame() - 4);
        auto t1 = Clock::now();
        restores.push_back(Ms(t0, t1));
        result.flagged += store.stats().flaggedGranules;
        result.restored += store.stats().changedGranules;
        frame = store.NewestFrame() + 1;
        for (int f = 0; f < 5; ++f) {
            Dirty(memory, rng, volume, pattern, hot);
            if (cold) sweeper->Run();
            t0 = Clock::now();
            store.Save(frame++);
            t1 = Clock::now();
            saves.push_back(Ms(t0, t1));
        }
    }
    result.saveMean = Mean(saves);
    result.saveP95 = P95(saves);
    result.restoreMean = Mean(restores);
    result.restoreP95 = P95(restores);
    result.flagged /= static_cast<uint64_t>(updates);
    result.restored /= static_cast<uint64_t>(updates);
    return result;
}

}  // namespace

TEST(mem_snapshot_bench) {
    std::string error;
    auto memory = GuestMemory::Create(&error);
    REQUIRE(memory);
    auto store = SnapshotStore::Create(memory->base());
    REQUIRE(store);
    const bool full = std::getenv("POYO_BENCH_FULL") != nullptr;
    const int updates = full ? 60 : 12;

    // Initial contents: random bytes over MEM1 and MEM2 (the first save copies all of it into the shadow).
    mem_test::Rng rng(poyo_test::Seed());
    for (uint32_t o = 0; o < 0x02000000u; o += 8) {
        const uint64_t v = rng.Next();
        std::memcpy(memory->base() + o, &v, 8);
    }
    for (uint32_t o = 0x10000000u; o < 0x14000000u; o += 8) {
        const uint64_t v = rng.Next();
        std::memcpy(memory->base() + o, &v, 8);
    }
    auto t0 = Clock::now();
    REQUIRE(store->Save(0));
    auto t1 = Clock::now();
    std::fprintf(stderr, "  first save (full copy of %.2f MiB): %.2f ms\n",
                 static_cast<double>(store->TrackedBytes()) / (1 << 20), Ms(t0, t1));

    // The bare dirty-map scan over the tracked map bytes (1.75 MiB), SIMD vs scalar, warm.
    {
        uint8_t* dirty = memory->DirtyMap();
        const SnapshotStore::Range* ranges = SnapshotStore::kDefaultRanges;
        volatile size_t sink = 0;
        double simd = 1e9, scalar = 1e9;
        for (int rep = 0; rep < 50; ++rep) {
            auto a = Clock::now();
            for (int r = 0; r < 3; ++r)
                poyopc::dirty::ScanAndClear(dirty + (ranges[r].windowOffset >> 6), ranges[r].size >> 6,
                                            [&](size_t i) { sink = sink + i; });
            auto b = Clock::now();
            for (int r = 0; r < 3; ++r)
                poyopc::dirty::ScanAndClearScalar(dirty + (ranges[r].windowOffset >> 6), ranges[r].size >> 6,
                                                  [&](size_t i) { sink = sink + i; });
            auto c = Clock::now();
            simd = std::min(simd, Ms(a, b));
            scalar = std::min(scalar, Ms(b, c));
        }
        std::fprintf(stderr, "  empty dirty-map scan (1.75 MiB): SIMD %.4f ms, scalar %.4f ms (best of 50)\n", simd,
                     scalar);
    }

    std::unique_ptr<Sweeper> sweeper;
    if (full) sweeper = std::make_unique<Sweeper>();
    std::fprintf(stderr, "  %-6s %-9s %-5s | %-17s | %-17s | %s\n", "dirty", "pattern", "cache", "save mean / p95 ms",
                 "load mean / p95 ms", "load flagged / rewritten");
    const uint32_t volumes[] = {0, 2000, 5000, 10000, 20000};
    for (bool cold : {false, true}) {
        if (cold && !full) break;
        for (Pattern pattern : {Pattern::WorkingSet, Pattern::Runs, Pattern::Scattered}) {
            for (uint32_t volume : volumes) {
                if (volume == 0 && pattern != Pattern::WorkingSet) continue;
                const Result r = Run(*memory, *store, volume, pattern, cold, updates, sweeper.get());
                std::fprintf(stderr, "  %-6u %-9s %-5s | %7.4f / %7.4f | %7.4f / %7.4f | %llu / %llu\n", volume,
                             Name(pattern), cold ? "cold" : "warm", r.saveMean, r.saveP95,
                             r.restoreMean, r.restoreP95, static_cast<unsigned long long>(r.flagged),
                             static_cast<unsigned long long>(r.restored));
                if (volume) CHECK(r.restored > 0);
            }
        }
    }
}
