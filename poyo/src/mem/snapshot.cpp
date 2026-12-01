#include "mem/snapshot.h"

#include "base/base.h"
#include "mem/dirty_scan.h"
#include "mem/guest_map.h"
#include "mem/vm.h"

#include <climits>
#include <cstring>
#include <new>
#include <vector>


#if POYO_HOST_X64
#include <emmintrin.h>
#elif POYO_HOST_A64
#include <arm_neon.h>
#endif

namespace poyo {

namespace {
constexpr uint32_t kScanUnit = dirty::kBlock << layout::kDirtyShift;  // 4 KiB of guest memory per scan block
constexpr uint32_t kPrefetchAhead = 4;
constexpr uint32_t kRestoreAhead = 8;
constexpr std::align_val_t kLine{64};

// 64-byte compare, inline (memcmp would be a call per granule).
POYO_FORCE_INLINE bool Differ(const uint8_t* a, const uint8_t* b) noexcept {
#if POYO_HOST_X64
    __m128i acc = _mm_and_si128(
        _mm_cmpeq_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(a)), _mm_loadu_si128(reinterpret_cast<const __m128i*>(b))),
        _mm_cmpeq_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(a + 16)),
                       _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + 16))));
    acc = _mm_and_si128(acc, _mm_cmpeq_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(a + 32)),
                                            _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + 32))));
    acc = _mm_and_si128(acc, _mm_cmpeq_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(a + 48)),
                                            _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + 48))));
    return _mm_movemask_epi8(acc) != 0xFFFF;
#elif POYO_HOST_A64
    const uint8x16_t x = vorrq_u8(veorq_u8(vld1q_u8(a), vld1q_u8(b)), veorq_u8(vld1q_u8(a + 16), vld1q_u8(b + 16)));
    const uint8x16_t y = vorrq_u8(veorq_u8(vld1q_u8(a + 32), vld1q_u8(b + 32)), veorq_u8(vld1q_u8(a + 48), vld1q_u8(b + 48)));
    return vmaxvq_u8(vorrq_u8(x, y)) != 0;
#endif
}

POYO_FORCE_INLINE void Copy(uint8_t* to, const uint8_t* from) noexcept { std::memcpy(to, from, SnapshotStore::kGranule); }

POYO_FORCE_INLINE void Prefetch(const void* p) noexcept { __builtin_prefetch(p); }

// Appends keys[0, count) to the candidate list, dropping keys already flagged (a bit per granule in `seen`). No
// branch on the bit: every candidate is written, the cursor advances only when its bit was clear. The current bitmap
// word stays in a register while consecutive keys share it (runs of neighbouring granules), so the loop does not
// wait on store-to-load forwarding through memory.
template <typename SourceOf>
POYO_FORCE_INLINE uint32_t FlagKeys(const uint32_t* keys, uint32_t count, uint64_t* seen, uint32_t* outKeys,
                                    const uint8_t** outSources, uint32_t flagged, SourceOf&& sourceOf) noexcept {
    if (count == 0) return flagged;
    uint32_t wordIndex = keys[0] >> 6;
    uint64_t word = seen[wordIndex];
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t key = keys[i];
        if ((key >> 6) != wordIndex) {
            seen[wordIndex] = word;
            wordIndex = key >> 6;
            word = seen[wordIndex];
        }
        const uint64_t bit = uint64_t{1} << (key & 63);
        outKeys[flagged] = key;
        outSources[flagged] = sourceOf(i, key);
        flagged += (word & bit) == 0;
        word |= bit;
    }
    seen[wordIndex] = word;
    return flagged;
}

uint8_t* AllocLines(uint64_t bytes) noexcept { return static_cast<uint8_t*>(::operator new[](bytes, kLine)); }
}  // namespace

void SnapshotStore::AlignedDelete::operator()(uint8_t* p) const noexcept { ::operator delete[](p, kLine); }

void SnapshotStore::Slot::Reserve(uint32_t records) noexcept {
    if (records <= capacity) return;
    // Grow geometrically and drop the old records: Reserve runs before a slot is (re)filled.
    uint32_t grown = capacity ? capacity : 1024;
    while (grown < records) grown = grown > UINT32_MAX / 2 ? records : grown * 2;
    keys.reset(new uint32_t[grown]);
    bytes.reset(AllocLines(uint64_t{grown} * kGranule));
    capacity = grown;
}

SnapshotStore::SnapshotStore() noexcept = default;
SnapshotStore::~SnapshotStore() { vm::FreeLarge(shadow_, TrackedBytes()); }

std::unique_ptr<SnapshotStore> SnapshotStore::Create(uint8_t* base, const Range* ranges, size_t count,
                                                     std::string* error) noexcept {
    const auto fail = [&](const char* text) {
        if (error) *error = text;
        return nullptr;
    };
    if (!base || count == 0 || count > kMaxRanges) return fail("snapshot: bad range list");
    std::unique_ptr<SnapshotStore> s(new SnapshotStore());
    s->base_ = base;
    struct CanonSpan {
        uint32_t start;
        uint32_t end;
    };
    std::vector<CanonSpan> canonSpans;
    uint64_t granules = 0;
    for (size_t i = 0; i < count; ++i) {
        const Range& r = ranges[i];
        if (r.windowOffset % kScanUnit != 0 || r.size % kScanUnit != 0 || r.size == 0 ||
            uint64_t{r.windowOffset} + r.size > layout::kWindowSize)
            return fail("snapshot: ranges must be 4 KiB aligned and inside the window");
        bool allRam = true;
        bool aliasOverlap = false;
        guest::ForEachSpan(r.windowOffset, r.size, [&](uint32_t, uint32_t len, uint32_t canon, bool ram) {
            if (!ram) {
                allRam = false;
                return;
            }
            const uint32_t end = canon + len;
            for (const CanonSpan& prev : canonSpans) {
                if (canon < prev.end && prev.start < end) {
                    aliasOverlap = true;
                    return;
                }
            }
            canonSpans.push_back({canon, end});
        });
        if (!allRam) return fail("snapshot: ranges must lie inside guest RAM");
        if (aliasOverlap) return fail("snapshot: ranges overlap");
        for (size_t j = 0; j < i; ++j)
            if (r.windowOffset < ranges[j].windowOffset + ranges[j].size &&
                ranges[j].windowOffset < r.windowOffset + r.size)
                return fail("snapshot: ranges overlap");
        s->ranges_[i] = {r.windowOffset, r.size / kGranule, static_cast<uint32_t>(granules)};
        granules += r.size / kGranule;
    }
    if (granules >= (uint64_t{1} << 31)) return fail("snapshot: too many granules");
    s->rangeCount_ = static_cast<uint32_t>(count);
    s->granules_ = static_cast<uint32_t>(granules);
    s->ranges_[count] = {0, 0, s->granules_};  // sentinel: Restore's range walk never runs past it
    s->shadow_ = vm::AllocateLarge(granules * kGranule, true);
    if (!s->shadow_) return fail("snapshot: cannot allocate the shadow image");
    // Uninitialized: the C library maps large arrays lazily, so scratch pages cost memory only once used.
    s->keys_.reset(new uint32_t[granules]);
    s->changed_.reset(new uint32_t[granules]);
    s->seen_.reset(new uint64_t[granules / 64 + 1]());
    // + 1: FlagKeys writes each candidate before knowing whether it is a repeat, so with every granule flagged the
    // next repeat lands one past the last real entry.
    s->flaggedKeys_.reset(new uint32_t[granules + 1]);
    s->flaggedSources_.reset(new const uint8_t*[granules + 1]);
    return s;
}

uint32_t SnapshotStore::WindowOffset(uint32_t key) const noexcept {
    uint32_t r = 0;
    while (key >= ranges_[r + 1].firstKey) ++r;  // a handful of ranges; the sentinel stops the walk
    return ranges_[r].windowOffset + (key - ranges_[r].firstKey) * kGranule;
}

int SnapshotStore::Find(int64_t frame) const noexcept {
    for (uint32_t n = 0; n < count_; ++n) {
        const uint32_t slot = (next_ + kCapacity - 1 - n) % kCapacity;
        if (slots_[slot].frame == frame) return static_cast<int>(slot);
    }
    return -1;
}

int64_t SnapshotStore::NewestFrame() const noexcept {
    return count_ ? slots_[(next_ + kCapacity - 1) % kCapacity].frame : INT64_MIN;
}
int64_t SnapshotStore::OldestFrame() const noexcept {
    return count_ ? slots_[(next_ + kCapacity - count_) % kCapacity].frame : INT64_MIN;
}

POYO_NOINLINE uint32_t SnapshotStore::CollectDirty() noexcept {
    uint8_t* dirty = base_ + layout::kDirtyOffset;
    uint32_t total = 0;
    for (uint32_t r = 0; r < rangeCount_; ++r) {
        const RangeInfo& range = ranges_[r];
        uint32_t* out = keys_.get() + total;
        uint32_t n = 0;
        const uint32_t firstKey = range.firstKey;
        dirty::ScanAndClear(dirty + (range.windowOffset >> layout::kDirtyShift), range.granules,
                            [&](size_t index) { out[n++] = firstKey + static_cast<uint32_t>(index); });
        rangeCounts_[r] = n;
        total += n;
    }
    return total;
}

bool SnapshotStore::Save(int64_t frame) noexcept {
    stats_ = {};
    if (count_ == 0) {
        // The first snapshot: the shadow takes every tracked byte; the slot records nothing (no older frame to undo
        // to). Whatever the dirty map held is covered by the copy.
        for (uint32_t r = 0; r < rangeCount_; ++r) {
            const RangeInfo& range = ranges_[r];
            std::memcpy(shadow_ + uint64_t{range.firstKey} * kGranule, base_ + range.windowOffset,
                        uint64_t{range.granules} * kGranule);
            std::memset(base_ + layout::kDirtyOffset + (range.windowOffset >> layout::kDirtyShift), 0,
                        range.granules);
        }
        slots_[0].frame = frame;
        slots_[0].count = 0;
        next_ = 1 % kCapacity;
        count_ = 1;
        return true;
    }
    if (frame <= NewestFrame()) return false;
    if (count_ == kCapacity) --count_;  // the oldest slot is the one at next_: reuse it

    const uint32_t dirtyCount = CollectDirty();
    Slot& slot = slots_[next_];
    slot.frame = frame;
    slot.count = 0;
    slot.Reserve(dirtyCount);
    uint32_t* outKeys = slot.keys.get();
    uint8_t* outBytes = slot.bytes.get();
    uint32_t saved = 0;
    const uint32_t* keys = keys_.get();
    for (uint32_t r = 0, at = 0; r < rangeCount_; at += rangeCounts_[r], ++r) {
        uint8_t* const memory = base_ + ranges_[r].windowOffset;
        const uint32_t firstKey = ranges_[r].firstKey;
        const uint32_t end = at + rangeCounts_[r];
        for (uint32_t i = at; i < end; ++i) {
            if (i + kPrefetchAhead < end) {
                // Dirty granules can be anywhere in ~100 MiB: fetch the next ones' lines while comparing this one.
                const uint32_t ahead = keys[i + kPrefetchAhead];
                Prefetch(shadow_ + uint64_t{ahead} * kGranule);
                Prefetch(memory + uint64_t{ahead - firstKey} * kGranule);
            }
            const uint32_t key = keys[i];
            const uint8_t* now = memory + uint64_t{key - firstKey} * kGranule;
            uint8_t* shadow = shadow_ + uint64_t{key} * kGranule;
            if (!Differ(now, shadow)) continue;  // written, but back to the saved bytes
            outKeys[saved] = key;
            // Plain stores, not streaming ones: a rollback usually reads the newest records back within a few frames,
            // and measured, streaming stores made Save ~2% faster but Restore ~10% slower.
            Copy(outBytes + uint64_t{saved} * kGranule, shadow);
            Copy(shadow, now);
            ++saved;
        }
    }
    slot.count = saved;
    next_ = (next_ + 1) % kCapacity;
    ++count_;
    stats_.dirtyGranules = dirtyCount;
    stats_.savedGranules = saved;
    return true;
}

bool SnapshotStore::Restore(int64_t frame, Changed* changed) noexcept {
    stats_ = {};
    const int found = Find(frame);
    if (found < 0) {
        if (changed) *changed = {};
        return false;
    }
    const uint32_t target = static_cast<uint32_t>(found);
    const uint32_t newest = (next_ + kCapacity - 1) % kCapacity;
    const uint32_t framesBack = (newest + kCapacity - target) % kCapacity;

    // The candidates: each discarded slot's keys (oldest slot first: a granule's first record after the target holds
    // its bytes at the target), then the keys dirty since the newest save (the shadow holds their bytes at the
    // target). Repeats are dropped through a bitmap (a bit per granule, 230 KiB for the default ranges: L2-resident),
    // which is all clear between calls.
    uint64_t* seen = seen_.get();
    uint32_t* flaggedKeys = flaggedKeys_.get();
    const uint8_t** flaggedSources = flaggedSources_.get();
    uint32_t flagged = 0;
    for (uint32_t n = 1; n <= framesBack; ++n) {
        const Slot& slot = slots_[(target + n) % kCapacity];
        const uint8_t* bytes = slot.bytes.get();
        flagged = FlagKeys(slot.keys.get(), slot.count, seen, flaggedKeys, flaggedSources, flagged,
                           [bytes](uint32_t i, uint32_t) { return bytes + uint64_t{i} * kGranule; });
    }
    const uint32_t dirtyCount = CollectDirty();
    uint8_t* const shadowBase = shadow_;
    flagged = FlagKeys(keys_.get(), dirtyCount, seen, flaggedKeys, flaggedSources, flagged,
                       [shadowBase](uint32_t, uint32_t key) { return shadowBase + uint64_t{key} * kGranule; });

    // Compare each granule with its bytes at the target, rewrite it if different, refresh the shadow. The candidates
    // are scattered over ~100 MiB: prefetch the memory, shadow and source lines a few granules ahead.
    uint32_t* changedOut = changed_.get();
    uint32_t changedCount = 0;
    for (uint32_t i = 0; i < flagged; ++i) {
        if (i + kRestoreAhead < flagged) {
            const uint32_t ahead = flaggedKeys[i + kRestoreAhead];
            Prefetch(base_ + WindowOffset(ahead));
            Prefetch(shadow_ + uint64_t{ahead} * kGranule);
            Prefetch(flaggedSources[i + kRestoreAhead]);
        }
        const uint32_t key = flaggedKeys[i];
        const uint8_t* source = flaggedSources[i];
        uint8_t* shadow = shadow_ + uint64_t{key} * kGranule;
        seen[key >> 6] = 0;  // every bit set in that word belongs to a flagged key: clearing it whole is exact
        const uint32_t offset = WindowOffset(key);
        uint8_t* now = base_ + offset;
        if (Differ(now, source)) {
            Copy(now, source);
            changedOut[changedCount++] = offset;
        }
        if (source != shadow) Copy(shadow, source);
    }

    next_ = (target + 1) % kCapacity;
    count_ -= framesBack;
    stats_.dirtyGranules = dirtyCount;
    stats_.flaggedGranules = flagged;
    stats_.changedGranules = changedCount;
    if (changed) *changed = {changedOut, changedCount};
    return true;
}

bool SnapshotStore::Materialize(int64_t frame, uint8_t* out) const noexcept {
    const int found = Find(frame);
    if (found < 0) return false;
    std::memcpy(out, shadow_, TrackedBytes());
    // Undo newest first, so each granule ends with its oldest record after the target: its bytes at the target.
    const uint32_t target = static_cast<uint32_t>(found);
    const uint32_t newest = (next_ + kCapacity - 1) % kCapacity;
    for (uint32_t slotIndex = newest; slotIndex != target; slotIndex = (slotIndex + kCapacity - 1) % kCapacity) {
        const Slot& slot = slots_[slotIndex];
        for (uint32_t i = 0; i < slot.count; ++i)
            Copy(out + uint64_t{slot.keys[i]} * kGranule, slot.bytes.get() + uint64_t{i} * kGranule);
    }
    return true;
}

}  // namespace poyo
