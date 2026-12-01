// SnapshotStore against a naive model (a full copy of the tracked bytes per snapshot): random store workloads through
// every MEM1 alias, host writes, same-value writes, saves, restores across the 16-slot ring (eviction included),
// unretained frames; restored bytes, the exact changed-granule lists, the dirty map and Materialize are compared.
#include "harness.h"
#include "mem_test_util.h"

#include "mem/guest_memory.h"
#include "mem/snapshot.h"
#include "mem/test_window.h"

#include <algorithm>
#include <cstring>
#include <deque>
#include <memory>
#include <string>
#include <vector>

using poyo::GuestMemory;
using poyo::SnapshotStore;
namespace layout = poyo::layout;

namespace {

using Range = SnapshotStore::Range;

std::vector<uint8_t> Capture(const uint8_t* base, const Range* ranges, size_t count) {
    std::vector<uint8_t> image;
    for (size_t r = 0; r < count; ++r)
        image.insert(image.end(), base + ranges[r].windowOffset, base + ranges[r].windowOffset + ranges[r].size);
    return image;
}

// Window offset of tracked byte index i.
uint32_t OffsetOf(const Range* ranges, size_t count, uint64_t i) {
    for (size_t r = 0; r < count; ++r) {
        if (i < ranges[r].size) return ranges[r].windowOffset + static_cast<uint32_t>(i);
        i -= ranges[r].size;
    }
    return 0xFFFFFFFFu;
}

// A guest address reaching canonical window offset o, through a random view.
uint32_t GuestAddress(uint32_t o, mem_test::Rng& rng) {
    if (o < layout::kMem1.size) {
        static constexpr uint32_t kViews[] = {0x80000000u, 0x82000000u, 0x84000000u, 0x86000000u,
                                              0xC0000000u, 0xC6000000u, 0x00000000u, 0x02000000u};
        return kViews[rng.Below(8)] + o;
    }
    static constexpr uint32_t kViews[] = {0x80000000u, 0xC0000000u, 0x00000000u};
    return kViews[rng.Below(3)] + o;
}

struct ModelSnapshot {
    int64_t frame;
    std::vector<uint8_t> image;
};

struct Harness {
    std::unique_ptr<GuestMemory> memory;
    std::unique_ptr<SnapshotStore> store;
    poyo::Bus bus;
    const Range* ranges;
    size_t count;
    uint64_t trackedBytes = 0;
    std::deque<ModelSnapshot> model;
    mem_test::Rng rng;

    Harness(const Range* r, size_t n, uint64_t seed) : ranges(r), count(n), rng(seed) {
        std::string error;
        memory = GuestMemory::Create(&error);
        if (!memory) return;
        bus = memory->MakeBus();
        store = SnapshotStore::Create(memory->base(), r, n, &error);
        for (size_t i = 0; i < n; ++i) trackedBytes += r[i].size;
    }

    uint32_t RandomOffset(uint32_t room) {
        const uint64_t i = rng.Next() % (trackedBytes - room);
        uint32_t o = OffsetOf(ranges, count, i);
        // Keep the access inside its range.
        for (size_t r = 0; r < count; ++r)
            if (o >= ranges[r].windowOffset && o < ranges[r].windowOffset + ranges[r].size &&
                o + room > ranges[r].windowOffset + ranges[r].size)
                o = ranges[r].windowOffset + ranges[r].size - room;
        return o;
    }

    void Mutate(int writes) {
        for (int w = 0; w < writes; ++w) {
            const uint32_t kind = rng.Below(10);
            if (kind < 6) {
                const uint32_t size = 1u << rng.Below(4);
                const uint32_t o = RandomOffset(size) & ~(size - 1);
                const uint32_t a = GuestAddress(o, rng);
                const uint64_t v = rng.Next();
                switch (size) {
                    case 1: poyo::BusWrite8(bus, a, static_cast<uint8_t>(v)); break;
                    case 2: poyo::BusWrite16(bus, a, static_cast<uint16_t>(v)); break;
                    case 4: poyo::BusWrite32(bus, a, static_cast<uint32_t>(v)); break;
                    default: poyo::BusWrite64(bus, a, v); break;
                }
            } else if (kind < 8) {
                // A same-value store: dirty but unchanged.
                const uint32_t o = RandomOffset(4) & ~3u;
                const uint32_t a = GuestAddress(o, rng);
                poyo::BusWrite32(bus, a, poyo::BusRead32(bus, a));
            } else if (kind < 9) {
                // A host write (DMA) of up to 300 bytes, possibly straddling granules.
                uint8_t bytes[300];
                const uint32_t size = 1 + rng.Below(300);
                for (uint32_t i = 0; i < size; ++i) bytes[i] = static_cast<uint8_t>(rng.Next());
                const uint32_t o = RandomOffset(size);
                memory->Write(GuestAddress(o, rng), bytes, size);
            } else {
                // Change a word and change it back before the next save.
                const uint32_t o = RandomOffset(4) & ~3u;
                const uint32_t a = GuestAddress(o, rng);
                const uint32_t old = poyo::BusRead32(bus, a);
                poyo::BusWrite32(bus, a, old ^ 0xFFFFFFFFu);
                poyo::BusWrite32(bus, GuestAddress(o, rng), old);
            }
        }
    }

    bool DirtyClear() const {
        for (size_t r = 0; r < count; ++r) {
            const uint8_t* d = memory->DirtyMap() + (ranges[r].windowOffset >> layout::kDirtyShift);
            for (uint32_t i = 0; i < ranges[r].size / 64; ++i)
                if (d[i]) return false;
        }
        return true;
    }
};

void RunModel(const Range* ranges, size_t count, int steps, uint64_t seed) {
    Harness h(ranges, count, seed);
    REQUIRE(h.memory && h.store);
    CHECK(!h.store->Restore(0));
    h.Mutate(200);
    int64_t frame = 10;
    REQUIRE(h.store->Save(frame));
    h.model.push_back({frame, Capture(h.memory->base(), ranges, count)});
    CHECK(h.DirtyClear());
    uint32_t restores = 0, saves = 1, evictions = 0, changedTotal = 0;
    for (int step = 0; step < steps; ++step) {
        const uint32_t op = h.rng.Below(100);
        if (op < 55) {
            h.Mutate(1 + static_cast<int>(h.rng.Below(60)));
        } else if (op < 85) {
            CHECK(!h.store->Save(h.model.back().frame));  // must be newer
            frame = h.model.back().frame + 1 + h.rng.Below(3);
            REQUIRE(h.store->Save(frame));
            ++saves;
            h.model.push_back({frame, Capture(h.memory->base(), ranges, count)});
            if (h.model.size() > SnapshotStore::kCapacity) {
                h.model.pop_front();
                ++evictions;
            }
            CHECK(h.DirtyClear());
            CHECK_EQ(h.store->Count(), h.model.size());
            CHECK_EQ(h.store->NewestFrame(), h.model.back().frame);
            CHECK_EQ(h.store->OldestFrame(), h.model.front().frame);
        } else if (op < 97) {
            // Restore a retained frame; prefer short distances like real rollbacks, sometimes the oldest.
            const size_t n = h.model.size();
            size_t back = h.rng.Below(4) == 0 ? h.rng.Below(static_cast<uint32_t>(n)) : h.rng.Below(std::min<uint32_t>(6, static_cast<uint32_t>(n)));
            const size_t index = n - 1 - back;
            const std::vector<uint8_t> before = Capture(h.memory->base(), ranges, count);
            const std::vector<uint8_t>& target = h.model[index].image;
            SnapshotStore::Changed changed;
            REQUIRE(h.store->Restore(h.model[index].frame, &changed));
            ++restores;
            const std::vector<uint8_t> after = Capture(h.memory->base(), ranges, count);
            CHECK_MSG(after == target, "restore to frame %lld (back %zu) left wrong bytes",
                      static_cast<long long>(h.model[index].frame), back);
            // The changed list is exactly the granules whose bytes differed.
            std::vector<uint32_t> expected;
            for (uint64_t g = 0; g < before.size() / 64; ++g)
                if (std::memcmp(before.data() + g * 64, target.data() + g * 64, 64) != 0)
                    expected.push_back(OffsetOf(ranges, count, g * 64));
            std::vector<uint32_t> got(changed.offsets, changed.offsets + changed.count);
            std::sort(got.begin(), got.end());
            std::sort(expected.begin(), expected.end());  // ranges need not be in window order
            CHECK_MSG(got == expected, "changed list: %zu reported, %zu expected", got.size(), expected.size());
            changedTotal += static_cast<uint32_t>(got.size());
            CHECK(h.DirtyClear());
            h.model.resize(index + 1);
            CHECK_EQ(h.store->Count(), h.model.size());
            CHECK_EQ(h.store->NewestFrame(), h.model.back().frame);
        } else {
            // Unretained frames are refused and change nothing.
            const std::vector<uint8_t> before = Capture(h.memory->base(), ranges, count);
            CHECK(!h.store->Restore(h.model.back().frame + 1000));
            CHECK(!h.store->Restore(h.model.front().frame - 1));
            CHECK(Capture(h.memory->base(), ranges, count) == before);
            // Materialize any retained frame.
            const size_t index = h.rng.Below(static_cast<uint32_t>(h.model.size()));
            std::vector<uint8_t> image(h.store->TrackedBytes());
            REQUIRE(h.store->Materialize(h.model[index].frame, image.data()));
            CHECK(image == h.model[index].image);
        }
        if (poyo_test::CurrentFailed()) return;
    }
    // The run must have exercised what it claims to.
    CHECK(restores > 50);
    CHECK(evictions > 10);
    CHECK(changedTotal > 100);
    std::fprintf(stderr, "  model run: %u saves, %u restores, %u ring evictions, %u changed granules\n", saves,
                 restores, evictions, changedTotal);
}

}  // namespace

TEST(mem_snapshot_model_small_ranges) {
    static constexpr Range kRanges[] = {
        {0x00000000u, 0x40000u},  // MEM1's start (stores through all its views)
        {0x01FF0000u, 0x10000u},  // MEM1's end
        {0x10000000u, 0x20000u},  // MEM2
        {0x20000000u, 0x40000u},  // the locked cache
    };
    RunModel(kRanges, 4, 6000, poyo_test::Seed());
}

TEST(mem_snapshot_model_dense_writes) {
    // A tiny range so most granules are dirty every frame (the compare / skip paths and full slots).
    static constexpr Range kRanges[] = {{0x10000000u, 0x1000u}, {0x00002000u, 0x1000u}};
    RunModel(kRanges, 2, 6000, poyo_test::Seed() ^ 0x5555);
}

TEST(mem_snapshot_rejects_bad_ranges) {
    std::string error;
    auto memory = GuestMemory::Create(&error);
    REQUIRE(memory);
    const Range misaligned[] = {{0x100u, 0x1000u}};
    CHECK(!SnapshotStore::Create(memory->base(), misaligned, 1, &error));
    const Range overlapping[] = {{0x0u, 0x2000u}, {0x1000u, 0x1000u}};
    CHECK(!SnapshotStore::Create(memory->base(), overlapping, 2, &error));
    const Range outside[] = {{0x3FFFF000u, 0x2000u}};
    CHECK(!SnapshotStore::Create(memory->base(), outside, 1, &error));
}

TEST(mem_snapshot_default_ranges) {
    // The real ranges over real memory: 1,839,104 granules; mirror stores reach the canonical dirty bytes.
    std::string error;
    auto memory = GuestMemory::Create(&error);
    REQUIRE(memory);
    auto store = SnapshotStore::Create(memory->base());
    REQUIRE(store);
    CHECK_EQ(store->TrackedGranules(), (0x02000000u + 0x05000000u + 0x40000u) / 64);
    poyo::Bus bus = memory->MakeBus();
    poyo::BusWrite32(bus, 0x80000100u, 1);
    poyo::BusWrite32(bus, 0x94FFFFC0u, 2);
    REQUIRE(store->Save(1));
    poyo::BusWrite32(bus, 0x86000100u, 0x11);      // MEM1 through its last copy
    poyo::BusWrite32(bus, 0xC2000140u, 0x12);      // and an uncached mirror
    poyo::BusWrite32(bus, 0x94FFFFC0u, 0x22);      // MEM2's host tail
    poyo::BusWrite32(bus, 0xE003FFC0u, 0x33);      // locked cache
    REQUIRE(store->Save(2));
    CHECK_EQ(store->stats().savedGranules, 4u);
    poyo::BusWrite32(bus, 0x80000100u, 0x99);
    poyo::BusWrite32(bus, 0x84000180u, 0x98);
    SnapshotStore::Changed changed;
    REQUIRE(store->Restore(1, &changed));
    CHECK_EQ(changed.count, 5u);  // 0x100, 0x140, 0x180, MEM2 tail, locked cache
    CHECK_EQ(poyo::BusRead32(bus, 0x80000100u), 1u);
    CHECK_EQ(poyo::BusRead32(bus, 0x82000140u), 0u);
    CHECK_EQ(poyo::BusRead32(bus, 0x80000180u), 0u);
    CHECK_EQ(poyo::BusRead32(bus, 0x94FFFFC0u), 2u);
    CHECK_EQ(poyo::BusRead32(bus, 0xE003FFC0u), 0u);
    std::vector<uint32_t> got(changed.offsets, changed.offsets + changed.count);
    std::sort(got.begin(), got.end());
    const std::vector<uint32_t> expected = {0x100u, 0x140u, 0x180u, 0x14FFFFC0u, 0x2003FFC0u};
    CHECK(got == expected);
    CHECK(!store->Contains(2));
    CHECK(store->Contains(1));
}

TEST(mem_snapshot_on_test_window) {
    // The store works over any layout base (no MEM1 aliasing needed when stores use the canonical addresses).
    poyo::TestWindow window;
    static constexpr Range kRanges[] = {{0x10000000u, 0x10000u}};
    auto store = SnapshotStore::Create(window.base(), kRanges, 1);
    REQUIRE(store);
    poyo::BusWrite32(window.bus(), 0x90000000u, 5);
    REQUIRE(store->Save(0));
    poyo::BusWrite32(window.bus(), 0x90000000u, 6);
    REQUIRE(store->Save(1));
    poyo::BusWrite32(window.bus(), 0x90000000u, 7);
    REQUIRE(store->Restore(0));
    CHECK_EQ(poyo::BusRead32(window.bus(), 0x90000000u), 5u);
}

#include "mem/dirty_scan.h"

TEST(mem_dirty_scan_matches_scalar) {
    // Odd multiples of 64 bytes exercise the 64-byte tail after the 128-byte main loop; densities from empty to full.
    mem_test::Rng rng(poyo_test::Seed() ^ 0xD1);
    alignas(64) static uint8_t simd[64 * 41];
    alignas(64) static uint8_t scalar[64 * 41];
    uint32_t mismatches = 0;
    for (int round = 0; round < 3000; ++round) {
        const size_t bytes = 64 * (1 + rng.Below(41));
        const uint32_t density = rng.Below(5);  // 0: empty ... 4: dense
        for (size_t i = 0; i < bytes; ++i) {
            const bool set = density != 0 && rng.Below(1u << (2 * (4 - density) + 1)) == 0;
            simd[i] = scalar[i] = set ? static_cast<uint8_t>(1 + rng.Below(255)) : 0;
        }
        std::vector<size_t> a, b;
        poyo::dirty::ScanAndClear(simd, bytes, [&](size_t i) { a.push_back(i); });
        poyo::dirty::ScanAndClearScalar(scalar, bytes, [&](size_t i) { b.push_back(i); });
        mismatches += a != b;
        for (size_t i = 0; i < bytes; ++i) mismatches += simd[i] != 0;
    }
    CHECK_EQ(mismatches, 0u);
}

TEST(mem_snapshot_rejects_aliased_mem1_ranges) {
    auto mem = GuestMemory::Create();
    REQUIRE(mem);
    // 0x00000000 and 0x02000000 alias the same MEM1 physical RAM and dirty bytes.
    static constexpr Range kAliased[] = {{0x00000000u, 0x10000u}, {0x02000000u, 0x10000u}};
    std::string err;
    CHECK(!SnapshotStore::Create(mem->base(), kAliased, 2, &err));
}
