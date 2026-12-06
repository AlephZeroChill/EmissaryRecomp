// gx_copy.cpp - Framebuffer Copy Operations
#include "gpu_backend.h"
#include "gx_internal.h"
#include "runtime_log.h"

#include "settings_overlay.h"
#include "det_clock.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <map>
#include <mutex>
#include <vector>
#include "hz_perf.h"

namespace {
// Copy destinations stay GPU-only until an explicit/lazy readback. Track the
// guest ranges that own those results so a later data-cache flush over a reused
// allocation can retire the stale GPU texture before it is considered by a
// subsequent GXLoadTexObj. There is at most one live range per destination;
// rewriting the destination replaces its previous extent.
std::mutex g_efbCopyDestinationsMutex;
std::map<uint32_t, uint32_t> g_efbCopyDestinations;
uint32_t g_largestEfbCopyDestination = 0;
// The 4 KB pages that hold a destination, a bit per page (canonical address >> 12, modulo 128K pages: an alias only
// costs a locked check), so the range checks below take the lock only for ranges touching such a page. Data-cache ops
// and DMA writes (locked-cache stores in nw4r g3d's matrix work) run thousands of times a frame and copy destinations
// are a handful of textures: ~1% of the game thread in P+ online play went to this lock. Written under the lock: set
// when a destination is added (the game thread, GX__CopyTex_HLE), recomputed when destinations are retired, each word
// stored once with its final bits, so a reader sees a superset of the destinations' pages until they are retired; after
// an addition only another thread's concurrent check can miss it, which with the lock was a matter of timing as well.
constexpr uint32_t kEfbCopyPageBits = 1u << 17;
std::array<std::atomic<uint64_t>, kEfbCopyPageBits / 64> g_efbCopyPages{};

void MarkEfbCopyPages(std::array<uint64_t, kEfbCopyPageBits / 64>& words, uint64_t start, uint64_t size) {
    const uint64_t first = start >> 12, last = (start + size - 1) >> 12;
    for (uint64_t page = first; page <= last && page - first < kEfbCopyPageBits; ++page) {
        const uint32_t bit = static_cast<uint32_t>(page) & (kEfbCopyPageBits - 1);
        words[bit >> 6] |= 1ull << (bit & 63);
    }
}

bool TouchesEfbCopyPage(uint64_t start, uint64_t end) {
    const uint64_t first = start >> 12, last = (end - 1) >> 12;
    if (last - first >= kEfbCopyPageBits) {
        return true;
    }
    for (uint64_t page = first; page <= last; ++page) {
        const uint32_t bit = static_cast<uint32_t>(page) & (kEfbCopyPageBits - 1);
        if (g_efbCopyPages[bit >> 6].load(std::memory_order_acquire) & (1ull << (bit & 63))) {
            return true;
        }
    }
    return false;
}

void RememberEfbCopyDestination(uint32_t addr, uint32_t size) {
    if (size == 0) {
        return;
    }
    std::lock_guard<std::mutex> guard(g_efbCopyDestinationsMutex);
    const uint64_t start = CanonicalizeGxMainRamAddress(addr);
    g_efbCopyDestinations[static_cast<uint32_t>(start)] = size;
    // A conservative monotonic maximum lets invalidation jump directly to
    // the only map interval that could overlap instead of walking every copy
    // destination on every DCStoreRange.
    g_largestEfbCopyDestination = std::max(g_largestEfbCopyDestination, size);
    const uint64_t first = start >> 12, last = (start + size - 1) >> 12;
    for (uint64_t page = first; page <= last && page - first < kEfbCopyPageBits; ++page) {
        const uint32_t bit = static_cast<uint32_t>(page) & (kEfbCopyPageBits - 1);
        auto& word = g_efbCopyPages[bit >> 6];
        word.store(word.load(std::memory_order_relaxed) | (1ull << (bit & 63)), std::memory_order_release);
    }
}

} // namespace

// A data-cache op over a GXCopyTex destination is the game about to read the copy with its CPU (SPM's offscreen
// effects: doors, the 3D flip, character switches copy the screen, then DCFlushRange it and move the pixels into
// their own buffers). Copies are GPU-only, so download any that are still pending into RAM first.
void DownloadEfbCopiesForRange(uint32_t addr, uint32_t size) {
    if (size == 0) {
        return;
    }
    const uint64_t start = CanonicalizeGxMainRamAddress(addr);
    const uint64_t end = start + size;
    if (!TouchesEfbCopyPage(start, end)) {
        return;
    }
    std::vector<uint32_t> overlapping;
    {
        std::lock_guard<std::mutex> guard(g_efbCopyDestinationsMutex);
        const uint64_t earliest = start > g_largestEfbCopyDestination ? start - g_largestEfbCopyDestination : 0;
        for (auto it = g_efbCopyDestinations.lower_bound(static_cast<uint32_t>(earliest));
             it != g_efbCopyDestinations.end() && static_cast<uint64_t>(it->first) < end; ++it) {
            if (static_cast<uint64_t>(it->first) + it->second > start) overlapping.push_back(it->first);
        }
    }
    if (!overlapping.empty()) {
        GX_HLE_FlushDirectFifo();
    }
    for (const uint32_t copyAddr : overlapping) {
        GetGpuBackend().FlushEfbCopyToRam(copyAddr);  // no-op unless still pending
    }
}

bool EfbCopyPagesTouched(uint32_t addr, uint32_t size) {
    if (size == 0) {
        return false;
    }
    const uint64_t start = CanonicalizeGxMainRamAddress(addr);
    return TouchesEfbCopyPage(start, start + size);
}

void InvalidateEfbCopyDestinationsForRange(uint32_t addr, uint32_t size) {
    if (size == 0) {
        return;
    }

    const uint64_t dirtyStart = CanonicalizeGxMainRamAddress(addr);
    const uint64_t dirtyEnd = dirtyStart + size;
    if (!TouchesEfbCopyPage(dirtyStart, dirtyEnd)) {
        return;
    }
    std::vector<uint32_t> retired;
    {
        std::lock_guard<std::mutex> guard(g_efbCopyDestinationsMutex);
        const uint64_t earliestCandidate =
            dirtyStart > g_largestEfbCopyDestination ? dirtyStart - g_largestEfbCopyDestination : 0;
        for (auto it = g_efbCopyDestinations.lower_bound(static_cast<uint32_t>(earliestCandidate));
             it != g_efbCopyDestinations.end() && static_cast<uint64_t>(it->first) < dirtyEnd;) {
            const uint64_t copyStart = it->first;
            const uint64_t copyEnd = copyStart + it->second;
            if (dirtyEnd <= copyStart || dirtyStart >= copyEnd) {
                ++it;
                continue;
            }
            retired.push_back(it->first);
            it = g_efbCopyDestinations.erase(it);
        }
        if (!retired.empty()) {
            // The pages of what is left (a handful of destinations), each word stored once: its bits only clear.
            static std::array<uint64_t, kEfbCopyPageBits / 64> words;
            words.fill(0);
            for (const auto& [copyStart, copySize] : g_efbCopyDestinations) {
                MarkEfbCopyPages(words, copyStart, copySize);
            }
            for (size_t i = 0; i < words.size(); ++i) {
                if (g_efbCopyPages[i].load(std::memory_order_relaxed) != words[i]) {
                    g_efbCopyPages[i].store(words[i], std::memory_order_release);
                }
            }
        }
    }

    // Preserve FIFO ordering: the destroy command is emitted before any later
    // texture load that can consume the freshly flushed RAM bytes.
    if (!retired.empty()) {
        GX_HLE_FlushDirectFifo();
    }
    for (const uint32_t copyAddr : retired) {
        GetGpuBackend().DestroyCopyTex(copyAddr);
    }
}

namespace {
void OnHardwareCopyTex(uint32_t physAddr, uint32_t sizeBytes) {
    RememberEfbCopyDestination(physAddr, sizeBytes);
}
}  // namespace

void GX_HLE_InitCopyCallbacks() {
    static bool s_inited = false;
    if (!s_inited) {
        s_inited = true;
        GetGpuBackend().SetCopyTexCallback(OnHardwareCopyTex);
    }
}

extern "C" void GX_HLE_FIFO_WriteBurst(const uint8_t* data, uint32_t sizeBytes);

// ============================================================================
// Early present
// ============================================================================
//
// Brawl draws a frame's picture after the frame's game logic but copies it to its XFB only at the start of the next
// frame's drawing (GXCopyDisp in gfDisplay, 0x80023ECC), after the next frame's logic and its wait for a free XFB
// (0x80023AE4, VIWaitForRetrace): presenting at that copy showed every picture a frame late. The picture is done at the
// frame's end, where gfApplication's loop ends the frame with GXSetDrawSync(0xFFE0) and GXFlush (0x80023C70, called at
// 0x800174F0, just before Brawl Online's FRAME_END hook). The early present shows it there (FrameEndFlush): the EFB as
// it is goes to the display copy with the last GXCopyDisp's settings and the frame ends, presented, or in a rollback's
// re-run not (VI_HLE_PresentSuppressed, which still describes the pass that drew the picture: the next pass sets it at
// its loop top). The game's own copy of that picture a frame later then only clears the EFB and consumes its XFB,
// keeping its frame-boundary work where it was (VI_HLE_DisplayCopyNotPresented). Presentation only: guest memory, the VI
// state the game reads and every guest-visible order are unchanged.
//
// A display copy with no frame end since the one before (a loop that does not end its frames with the token) is
// presented at the copy, as before; a frame end with no display copy since the last one (gfDisplay's no-copy path)
// presents nothing, as before.
//
// Deterministic timing (Brawl Online) only: without it the copy also paces the game to the retrace, which stays there.
// BRAWL_EARLY_PRESENT=0: present at the copy, as before.
namespace {
bool EarlyPresentOn() {
    static const bool on = [] {
        const char* v = std::getenv("BRAWL_EARLY_PRESENT");
        const bool enabled = DetClock::Enabled() && !(v != nullptr && v[0] == '0');
        RT_LOGF(RT_TAG_GX, "early present %s (BRAWL_EARLY_PRESENT)\n", enabled ? "on" : "off");
        return enabled;
    }();
    // Not while an older replay plays as it was recorded (DetClock::SetFrameEndPresent).
    return on && DetClock::FrameEndPresent();
}

constexpr uint8_t kBpPeTokenInt = 0x48;         // GXSetDrawSync's first write (then PE_TOKEN, 0x47)
constexpr uint32_t kFrameEndToken = 0xFFE0;     // gfApplication's frame end (0x80023C70)
// Game thread only (the g3d native draw worker replays GX calls too, and never these).
bool s_copyAwaitsFrameEnd = false;  // the last display copy was not presented: the next frame end presents
bool s_frameEndTokenSeen = false;   // the frame end's token went down the FIFO; its GXFlush follows

// Ends the Aurora frame with its overlay and presents it (or not, in a rollback's re-run). Join the frame worker at its
// DONE phase first (not the cheaper SEALED phase GXDrawDone waits for): ImGui's draw lists, owned by Aurora's render
// worker, replay during encode; aurora_end_frame would join there anyway.
void PresentFrame(bool atDisplayCopy) {
    // Hidden rollback resimulation frames are discarded by VI_HLE_PresentFrame; don't stall on the
    // frame worker or build the ImGui overlay just to throw them away.
    if (!VI_HLE_PresentSuppressed()) {
        GetGpuBackend().WaitForFrameWorker();
        settings_overlay::Draw();
    }
    // At the copy: seal, pace to the VI retrace boundary (not under deterministic timing, where a match's frame is held
    // to its due time by Aurora instead) and pre-warm the next frame.
    VI_HLE_PresentFrame(/*presentedXfb=*/true, /*paceToRetrace=*/atDisplayCopy, atDisplayCopy);
}
}  // namespace

bool GX_HLE_PresentsAtFrameEnd() { return EarlyPresentOn(); }

void GX_HLE_NoteDrawSyncToken(uint32_t bpWord) {
    if ((bpWord >> 24) == kBpPeTokenInt && (bpWord & 0xFFFFu) == kFrameEndToken && EarlyPresentOn()) {
        s_frameEndTokenSeen = true;
    }
}

void GX_HLE_FrameEndFlush() {
    if (!s_frameEndTokenSeen) return;
    s_frameEndTokenSeen = false;
    if (!s_copyAwaitsFrameEnd) return;
    s_copyAwaitsFrameEnd = false;
    HZ_PHASE(kHzCopyDispTicks);
    if (GetGpuBackend().IsDiscardingDraws()) {
        PresentFrame(/*atDisplayCopy=*/false);
        return;
    }
    EnsureAuroraFrameActive();
    GX_HLE_FlushDirectFifo();
    if (!VI_HLE_PresentSuppressed()) GetGpuBackend().EarlyDisplayCopy();  // a re-run's frame is not shown: no copy
    GetGpuBackend().KeepEfbOnce();  // the game's own copies of this picture come after the frame ends here
    // Flush after queueing the copy so aurora-gx decodes the resolve in parallel with PresentFrame's
    // frame-worker wait and overlay draw.
    GetGpuBackend().OrderPoint();
    PresentFrame(/*atDisplayCopy=*/false);
}

namespace {
inline void AppendBpPacket(uint8_t*& dst, uint32_t bpWord) noexcept {
    dst[0] = 0x61u;
    dst[1] = static_cast<uint8_t>(bpWord >> 24);
    dst[2] = static_cast<uint8_t>(bpWord >> 16);
    dst[3] = static_cast<uint8_t>(bpWord >> 8);
    dst[4] = static_cast<uint8_t>(bpWord);
    dst += 5;
}
}  // namespace

extern "C" void GX__CopyDisp_HLE(uint32_t da, uint32_t c) {
    HZ_PHASE(kHzCopyDispTicks);
    EnsureAuroraFrameActive();
    GX_HLE_InitCopyCallbacks();

    // Its picture was presented at the frame end before it (early present): only the copy's clear.
    const bool discarding = GetGpuBackend().IsDiscardingDraws();
    const bool presentedEarly = EarlyPresentOn() && !s_copyAwaitsFrameEnd;
    if (!discarding) {
        if (presentedEarly) {
            GetGpuBackend().CopyDispClearOnlyOnce();
        } else if (VI_HLE_KeepDisplayCopy()) {
            GetGpuBackend().KeepDisplayCopyOnce();  // rollback: show the previous image again
        }
    }

    // Emit the real hardware BP sequence from translated Revolution SDK's __gx shadow state so
    // Aurora executes BP 0x52 natively and .dff recordings capture authentic hardware FIFO bytes.
    uint32_t gd = 0;
    try { gd = Memory::Read32(kGXDataPtrAddr); } catch (...) {}
    if (gd != 0) {
        try {
            uint8_t pkts[5 * 10];
            uint8_t* p = pkts;
            const uint32_t cmode0 = Memory::Read32(gd + 0x220u);
            const uint32_t zmode = Memory::Read32(gd + 0x228u);
            if (c != 0) {
                AppendBpPacket(p, zmode | 0x0000000Fu);
                AppendBpPacket(p, cmode0 & ~0x00000003u);
            }
            AppendBpPacket(p, Memory::Read32(gd + 0x230u));  // BP 0x49: cpDispSrc
            AppendBpPacket(p, Memory::Read32(gd + 0x234u));  // BP 0x4A: cpDispSize
            AppendBpPacket(p, Memory::Read32(gd + 0x238u));  // BP 0x4D: cpDispStride
            AppendBpPacket(p, 0x4B000000u | ((da & 0x1FFFFFFFu) >> 5));
            const uint32_t bp52 =
                (Memory::Read32(gd + 0x23Cu) & ~0xFF000800u) | 0x52004000u | (c ? 0x00000800u : 0u);
            Memory::Write32(gd + 0x23Cu, bp52);
            AppendBpPacket(p, bp52);
            if (c != 0) {
                AppendBpPacket(p, zmode);
                AppendBpPacket(p, cmode0);
            }
            Memory::Write16(gd + 2u, 0);
            GX_HLE_FIFO_WriteBurst(pkts, static_cast<uint32_t>(p - pkts));
        } catch (...) {}
    }
    if (!discarding) {
        GX_HLE_FlushDirectFifo();
        GetGpuBackend().OnFrameBoundary();
        GetGpuBackend().OrderPoint();
    }
    ++g_gxFrameCount;
    VI_HLE_SetXfbReady(da);
    if (presentedEarly) {
        VI_HLE_DisplayCopyNotPresented();
        s_copyAwaitsFrameEnd = true;
        return;
    }
    // Present now so post-copy draws don't leak into this frame.
    PresentFrame(/*atDisplayCopy=*/true);
}

PPC_NATIVE_OVERRIDE_VOID(801f1d24, GX__CopyDisp_HLE, (uint32_t da, uint32_t c), (da, c));
