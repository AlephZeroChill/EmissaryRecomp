// PoyoPC: rollback snapshots of guest RAM driven by the dirty map (a byte per 64-byte granule, set by every store).
//
// Design (single-threaded, data-oriented). The store keeps a SHADOW image: every tracked granule's bytes as of the
// newest snapshot. Each snapshot slot is an UNDO record: the pre-images (the shadow's bytes) of the granules that
// changed since the previous snapshot.
//   Save(f):    scan + clear the dirty map over the tracked ranges; for each dirty granule whose bytes differ from
//               the shadow, append (key, shadow bytes) to f's slot and refresh the shadow. A dirty granule whose bytes
//               came back to the same value costs a compare and nothing else.
//   Restore(t): the granules that can differ from t are those in the slots after t (their first record after t holds
//               exactly the bytes at t) and those dirty since the newest save (the shadow holds their bytes at t).
//               Repeats are dropped branch-free through a bitmap (a bit per granule, 230 KiB: L2-resident); then each
//               candidate is compared with its bytes at t (prefetching a few ahead) and rewritten only if different;
//               the shadow takes the restored bytes; the slots after t are discarded. The rewritten granules are
//               reported (the engine invalidates compiled code overlapping them).
// Compared with wiicompiled's BrawlRollback::SnapshotStore (post-image slots + a base image the oldest slot is
// evicted into + per-granule latest-copy links validated on restore), the undo form needs no eviction copy (the
// oldest slot is simply reused), no latest-link table and no link validation, and skips unchanged-but-dirty granules.
// Measured dead ends (tests/mem_snapshot_bench.cpp): a k-way merge of the sorted lists instead of the bitmap (its
// data-dependent compares mispredict: as slow as the apply itself), streaming stores for slot records (Save -2%,
// Restore +10%: rollbacks read recent records back while they are still cached).
// Memory: one shadow of the tracked bytes (112.25 MiB for the default ranges, huge-page hinted) plus the slots'
// records (64 B + 4 B per saved granule, slot buffers kept and grown geometrically).
//
// Tracked ranges are canonical window offsets: by default MEM1's first copy (its other copies' bytes AND dirty bytes
// are OS aliases, see guest_memory.h), MEM2 with its 16 MiB host tail, and the locked cache: 1,839,104 granules.
// Restore writes guest memory directly (no dirty marks, no policy): afterwards memory == snapshot t, dirty map clear.
#pragma once

#include "mem/layout.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace poyopc {

class SnapshotStore {
public:
    static constexpr uint32_t kGranule = 64;
    static constexpr uint32_t kCapacity = 16;
    static constexpr uint32_t kMaxRanges = 8;

    // A tracked range of canonical window offsets. windowOffset and size must be multiples of 4 KiB (64 dirty bytes:
    // the scan's unit).
    struct Range {
        uint32_t windowOffset;
        uint32_t size;
    };
    static constexpr Range kDefaultRanges[3] = {
        {layout::kMem1.windowOffset, layout::kMem1.size},
        {layout::kMem2.windowOffset, layout::kMem2.size},
        {layout::kLockedCache.windowOffset, layout::kLockedCache.size},
    };

    // `base` is the layout base (GuestMemory::base(), or a TestWindow's). Null + *error on bad ranges.
    static std::unique_ptr<SnapshotStore> Create(uint8_t* base, const Range* ranges = kDefaultRanges, size_t count = 3,
                                                 std::string* error = nullptr) noexcept;
    ~SnapshotStore();
    SnapshotStore(const SnapshotStore&) = delete;
    SnapshotStore& operator=(const SnapshotStore&) = delete;

    // Snapshot of the current memory as frame `frame`, which must be newer than every retained frame. The first save
    // copies every tracked byte into the shadow (and clears the dirty map); later saves cost the dirty map scan plus
    // the changed granules. When kCapacity snapshots are retained, the oldest is dropped. False if frame is not newer.
    bool Save(int64_t frame) noexcept;

    // The granules a Restore rewrote, as canonical window offsets (64-byte aligned), in no particular order. MEM1 offsets stand for all
    // four of the bank's copies. Valid until the next Save / Restore.
    struct Changed {
        const uint32_t* offsets = nullptr;
        size_t count = 0;
    };
    // Rewinds memory to retained frame `frame` and discards the newer snapshots. False (nothing done) if `frame` is
    // not retained.
    bool Restore(int64_t frame, Changed* changed = nullptr) noexcept;

    bool Contains(int64_t frame) const noexcept { return Find(frame) >= 0; }
    uint32_t Count() const noexcept { return count_; }
    int64_t NewestFrame() const noexcept;  // INT64_MIN when empty
    int64_t OldestFrame() const noexcept;  // INT64_MIN when empty
    // Tracked bytes in range order (the layout of Materialize's output).
    uint64_t TrackedBytes() const noexcept { return uint64_t{granules_} * kGranule; }
    uint32_t TrackedGranules() const noexcept { return granules_; }
    // The tracked bytes as of retained frame `frame` into out[TrackedBytes()] (desync dumps, tests).
    bool Materialize(int64_t frame, uint8_t* out) const noexcept;

    // Counters of the last call, for benchmarks and telemetry.
    struct Stats {
        uint32_t dirtyGranules = 0;    // dirty granules found by the scan
        uint32_t savedGranules = 0;    // records written by the last Save
        uint32_t flaggedGranules = 0;  // granules a Restore had to compare
        uint32_t changedGranules = 0;  // granules a Restore rewrote
    };
    const Stats& stats() const noexcept { return stats_; }

private:
    struct RangeInfo {
        uint32_t windowOffset;
        uint32_t granules;
        uint32_t firstKey;
    };
    struct AlignedDelete {
        void operator()(uint8_t* p) const noexcept;
    };
    using AlignedBytes = std::unique_ptr<uint8_t[], AlignedDelete>;  // 64-byte aligned: one granule = one line
    struct Slot {
        int64_t frame = 0;
        uint32_t count = 0;
        uint32_t capacity = 0;
        std::unique_ptr<uint32_t[]> keys;  // ascending (the scan's order)
        AlignedBytes bytes;                // count * kGranule pre-images
        void Reserve(uint32_t records) noexcept;
    };

    SnapshotStore() noexcept;
    int Find(int64_t frame) const noexcept;
    // Scans and clears the tracked dirty bytes, writing the dirty keys (ascending) to keys_ and each range's count to
    // rangeCounts_. Returns the total.
    uint32_t CollectDirty() noexcept;
    uint32_t WindowOffset(uint32_t key) const noexcept;

    uint8_t* base_ = nullptr;
    RangeInfo ranges_[kMaxRanges + 1] = {};  // + a sentinel whose firstKey is granules_
    uint32_t rangeCounts_[kMaxRanges] = {};
    uint32_t rangeCount_ = 0;
    uint32_t granules_ = 0;

    uint8_t* shadow_ = nullptr;          // granules_ * kGranule, page aligned (vm::AllocateLarge, huge-page hint)
    std::unique_ptr<uint32_t[]> keys_;   // scratch: dirty keys (granules_ entries)
    std::unique_ptr<uint32_t[]> changed_;
    std::unique_ptr<uint64_t[]> seen_;         // Restore: a bit per granule already flagged (all clear between calls)
    std::unique_ptr<uint32_t[]> flaggedKeys_;  // Restore's merged candidates and their bytes at the target
    std::unique_ptr<const uint8_t*[]> flaggedSources_;
    Slot slots_[kCapacity];
    uint32_t next_ = 0;   // slot the next Save fills
    uint32_t count_ = 0;  // retained snapshots
    Stats stats_;
};

}  // namespace poyopc
