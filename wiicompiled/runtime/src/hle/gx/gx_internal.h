#pragma once

#include "hle_stubs.h"
#include "memory.h"
#include "gx_guest_write.h"
#include "g3d_native.h"  // G3D_REC_HLE: the native g3d path's verification recorder
#include "ppc_runtime.h"
#include "aurora_events.h"
#include "gx_texture_binding_contract.h"
#include "guest_thread_guard.h"

#include <algorithm>

#include <dolphin/gx/GXLighting.h>
#include <dolphin/gx/GXFifo.h>
#include <dolphin/gx/GXManage.h>
#include <dolphin/gx/GXFrameBuffer.h>
#include <dolphin/gx/GXTexture.h>
#include <dolphin/gx/GXDispList.h>
#include <dolphin/gx/GXGet.h>
#include <dolphin/gx/GXTransform.h>
#include <dolphin/gx/GXCull.h>
#include <dolphin/gx/GXPixel.h>
#include <dolphin/gx/GXTev.h>
#include <dolphin/gx/GXBump.h>
#include <dolphin/gx/GXGeometry.h>
#include <dolphin/gx/GXVert.h>
#include <dolphin/gx/GXExtra.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <set>
#include <map>
#include <unordered_map>
#include <vector>
#include <type_traits>
#include <memory>
#include <thread>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <new>
#include <cstdlib>

// GXGetTexBufferSize walks the mip chain level by level for every texture a draw plans to load (PlanTexLoad) and every
// texture object check (gx_objects.cpp); a frame uses a few dozen distinct (size, format, mip) combinations, kept here
// per thread. Exact: the size is a pure function of the arguments. Formats past 16 bits are not cached.
inline uint32_t CachedTexBufferSize(uint16_t width, uint16_t height, uint32_t format, GXBool mips, uint8_t maxLod) {
    if (format > 0xFFFFu) return GXGetTexBufferSize(width, height, format, mips, maxLod);
    struct Entry {
        uint64_t key;
        uint32_t size;
    };
    static thread_local Entry cache[64];
    const uint64_t key = (uint64_t{width} | uint64_t{height} << 16 | uint64_t{format} << 32 |
                          uint64_t{mips != 0 ? 1u : 0u} << 48 | uint64_t{maxLod} << 49) + 1u;  // never 0 (empty)
    Entry& entry = cache[(key * 0x9E3779B97F4A7C15ull) >> 58];
    if (entry.key == key) return entry.size;
    const uint32_t size = GXGetTexBufferSize(width, height, format, mips, maxLod);
    entry = {key, size};
    return size;
}
#include <cstring>
#include <limits>
#include <mutex>
#include <cmath>
#include <stdexcept>

#include <aurora/aurora.h>

namespace aurora::gfx {
bool is_offscreen() noexcept;
}

// --- Constants ---
constexpr uint32_t kGXDataPtrAddr = 0x805A37B0;     // __GXData (NSMBW)
constexpr uint32_t kDlFifoAddr = 0x804DF030;        // DisplayListFifo (NSMBW)
constexpr uint32_t kDlWritePtrAddr = 0x804DF044;    // DisplayListFifo + 0x14
constexpr uint32_t kDlCountAddr = 0x804DF04C;       // DisplayListFifo + 0x1C
constexpr uint32_t kDlWrapFlagOffset = 0x20;
constexpr uint32_t kMaxTluts = 20;
constexpr uint32_t kGxDrawDoneFlagAddr = 0x805A08C0;  // DrawDone (NSMBW)

// --- External Declarations ---
extern "C" void GXInitTexObjTlut(GXTexObj* obj, u32 tlut);
extern "C" int32_t OS__DisableInterrupts_HLE();
extern "C" int32_t OS__RestoreInterrupts_HLE(int32_t level);
extern "C" uint32_t __OSSetInterruptHandler_801a65f8_hle(uint32_t interrupt, uint32_t handler);
extern "C" uint32_t __OSUnmaskInterrupts_801a69bc_hle(uint32_t mask);
extern "C" uint32_t OS__GetCurrentThread_801a98b0_hle();
extern "C" void GX__SetCPUFifo_HLE(uint32_t fifoAddr);
extern "C" void GX__SetDirtyState_HLE();
extern "C" void GX__CallDisplayList_HLE(uint32_t listAddr, uint32_t nbytes);

extern std::atomic_bool g_auroraFrameActive;
extern std::atomic_bool g_auroraFrameHadWork;

inline void GXMarkFrameWork() {
    g_auroraFrameHadWork.store(true, std::memory_order_release);
}

// --- Global State ---
extern "C" {
extern int g_gxFrameCount;

extern int32_t g_scissorLeft;
extern int32_t g_scissorTop;
extern int32_t g_scissorWidth;
extern int32_t g_scissorHeight;

extern float g_viewportState[6];
extern float g_projectionVector[7];
// The GX state's projection to Aurora when code changed it there since GXSetProjection (gx_transform.cpp): before
// every draw, as the SDK sends it with the next primitive.
extern "C" void GX_HLE_SyncGuestProjection();
}

// Decoded guest GXTexObj metadata. The sampler half is
// GxTextureBindingContract::SamplerState, shared with the binding record so the
// two field lists cannot drift; only the bookkeeping fields are added here.
struct TexObjMeta : GxTextureBindingContract::SamplerState {
    uint32_t userData = 0;
    bool needsUpload = true;
};

// --- Host-side texture object storage (audit F9) ---
// One hash-map slot per guest GXTexObj (see TexObjSlot) instead of two parallel maps, so
// GXLoadTexObj no longer pays redundant tree descents to reach state for the same object.
struct HleTexObj {
    alignas(GXTexObj) std::byte storage[sizeof(GXTexObj)]{};
    bool storageLive = false;
    bool constructed = false;

    HleTexObj() = default;
    ~HleTexObj() { Destroy(); }

    GXTexObj* PublicPtr() { return reinterpret_cast<GXTexObj*>(storage); }

    void EnsureStorageLive() {
        if (!storageLive) {
            std::memset(storage, 0, sizeof(storage));
            storageLive = true;
        }
    }

    void Destroy() {
        if (storageLive) {
            GXDestroyTexObj(PublicPtr());
            std::memset(storage, 0, sizeof(storage));
            storageLive = false;
            constructed = false;
        }
    }
};

struct GxTexPlanMemo;  // gx_texture.cpp: a deferred draw's remembered texture plan

// One entry of the texobj table, keyed by the guest GXTexObj address.
//
// Derives from TexObjMeta on purpose: `GetTexObjMeta()` hands out a reference to
// the base subobject, so the HLE's `GetTexObjMeta(oa) = meta;` writebacks assign
// only the decoded fields and leave the bookkeeping below intact.
struct TexObjSlot : TexObjMeta {
    // Guest address of the GXTexObj this slot describes (the map key), so the
    // index vectors can carry slot pointers instead of re-looking-up keys.
    uint32_t objAddr = 0;

    // Aurora-side object. Created lazily by CreateHostTexObj.
    std::unique_ptr<HleTexObj> host;

    // Byte-exact shadow of the last-decoded guest GXTexObj; served without a
    // diff only while guest bytes still match it. Games mutate these structs
    // with plain, unflushed CPU stores, so a generation-counter scheme can
    // miss writes; an earlier "freeze after two loads" version caused stale
    // texture binds on track reload. Re-comparing bytes per load is correct.
    uint64_t guestShadow[4] = {0, 0, 0, 0};
    bool hasGuestShadow = false;

    // DCStoreRange interval-index bookkeeping: what this slot currently
    // contributes to g_texObjIntervals, so a pending update that turns out to
    // be a no-op costs a compare instead of an erase + insert.
    uint32_t indexedDataAddr = 0;
    uint32_t indexedSize = 0;
    bool inIntervalIndex = false;
    bool pendingIntervalUpdate = false;

    // The object's remembered texture plan (gx_texture.cpp PlanTexLoad), allocated at its first repeatable plan and
    // kept for the slot's life (slots are never erased). A cache beside the decoded state, so mutable.
    mutable GxTexPlanMemo* planMemo = nullptr;
};

struct TlutObjMeta {
    uint32_t dataAddr = 0;
    uint16_t entries = 0;
    uint32_t format = 0;
    bool dirty = true;
};

using BoundTexInfo = GxTextureBindingContract::State;

// CanonicalizeGxMainRamAddress and the guest-write generation table live in
// gx_guest_write.h so the GX caches and the runtime-wide write notifiers share
// one address space and one table.

namespace GxDisplayListScanCache {

inline bool XfPayloadFits(uint32_t pos, uint32_t nbytes, uint16_t count) noexcept {
    const uint32_t payloadBytes = 4u + (static_cast<uint32_t>(count) + 1u) * 4u;
    return pos <= nbytes && payloadBytes <= nbytes - pos;
}

inline uint64_t MakeIdentityKey(uint32_t listAddr, uint32_t nbytes, uint64_t layoutHash) noexcept {
    const uint32_t canonicalAddr = CanonicalizeGxMainRamAddress(listAddr);
    uint64_t key = layoutHash;
    key ^= (static_cast<uint64_t>(canonicalAddr) << 32) | static_cast<uint64_t>(nbytes);
    key *= 1099511628211ull;
    key ^= static_cast<uint64_t>(canonicalAddr) * 0x9e3779b97f4a7c15ull;
    return key;
}

// Display-list identity uses a 64-bit content digest (XXH3, computed by the caller in
// gx_dl.cpp) instead of a shadow-copy memcmp, avoiding the multi-megabyte shadow and its extra read pass.
inline bool ContentDigestMatches(uint64_t storedDigest,
                                 uint32_t storedNbytes,
                                 uint64_t currentDigest,
                                 uint32_t currentNbytes) noexcept {
    return storedNbytes == currentNbytes && storedDigest == currentDigest;
}

inline bool CanReuse(uint32_t storedAddr,
                     uint32_t storedNbytes,
                     uint64_t storedLayoutHash,
                     uint64_t storedContentDigest,
                     uint32_t currentAddr,
                     uint32_t currentNbytes,
                     uint64_t currentLayoutHash,
                     uint64_t currentContentDigest) noexcept {
    return storedAddr == CanonicalizeGxMainRamAddress(currentAddr) &&
           storedLayoutHash == currentLayoutHash &&
           ContentDigestMatches(storedContentDigest, storedNbytes, currentContentDigest,
                                currentNbytes);
}

} // namespace GxDisplayListScanCache

struct VtxAttrFmt {
    GXCompCnt cnt = GX_POS_XYZ;
    GXCompType type = GX_F32;
    u8 frac = 0;
};

struct HleGxState {
    GXAttrType vtxDesc[26]{};
    VtxAttrFmt vtxAttrFmt[8][26]{};
    // Display-list scans key their decoded index bounds by the active vertex
    // layout. Most display lists reuse that layout, so its content hash is kept
    // by parts (part 0: vtxDesc; part 1 + f: vtxAttrFmt[f]) and only the parts a
    // real VCD/VAT mutation touched are rehashed; vtxLayoutHash combines the nine.
    // vtxLayoutDirty: bit per part whose vtxPartHash is stale, and
    // kVtxLayoutRecombine when only the combination is.
    static constexpr uint32_t kVtxPartDesc = 1u;
    static constexpr uint32_t kVtxPartsAll = 0x1FFu;
    static constexpr uint32_t kVtxLayoutRecombine = 1u << 9;
    static constexpr uint32_t VtxPartFmt(uint32_t fmt) noexcept { return 2u << fmt; }
    uint64_t vtxLayoutHash = 0;
    uint64_t vtxPartHash[9]{};
    uint32_t vtxLayoutDirty = kVtxPartsAll;
    // A label per part, fresh from a process-wide counter (NextVtxPartLabel) at
    // every mutation of that part, and copied only together with the part's
    // contents (snapshots, the draw workers' state hand-off). So two equal labels
    // mean equal contents, on any thread: the applied-state mirrors in gx_dl.cpp
    // record the label of what they copied and skip the compare when it matches.
    // Label 0 is the default contents every thread starts with.
    uint64_t vtxPartLabel[9]{};
    // Bumped on every real vtxDesc/vtxAttrFmt mutation. Consumers that mirror
    // this state (gx_dl.cpp's applied-state mirror) use it to detect that a
    // republish would be a no-op.
    uint32_t vtxStateGeneration = 0;
    struct VtxArray {
        uint32_t base = 0;
        uint32_t stride = 0;
    };
    VtxArray vtxArray[26]{};

    GXVtxFmt currentVtxFmt = GX_VTXFMT0;
    GXPrimitive currentPrim = GX_TRIANGLES;
    u32 vertsRemaining = 0;
    bool inBegin = false;
    bool auroraBeginCalled = false;
    bool dirty = false;

    GXAttr currentAttr = GX_VA_NULL;
    int currentComp = 0;
    float compBuffer[9]{}; 
    u32 rawCompBuffer[9]{};
    // Shared byte queue for MMIO FIFO command packets and in-begin vertex payload.
    std::array<uint8_t, 4096> fifoBytes{};
    size_t fifoReadOffset = 0;
    size_t fifoByteCount = 0;

    void ResetVertex();
    // `parts`: the parts (kVtxPartDesc, VtxPartFmt(f)) whose contents changed.
    void InvalidateVtxLayoutParts(uint32_t parts) noexcept {
        vtxLayoutDirty |= parts;
        ++vtxStateGeneration;
        for (uint32_t m = parts; m != 0; m &= m - 1) vtxPartLabel[__builtin_ctz(m)] = NextVtxPartLabel();
    }
    static uint64_t NextVtxPartLabel() noexcept;
    GXAttr NextEnabledAttr(int startAttr);
    int GetExpectedCompCount(GXAttr attr, const VtxAttrFmt& fmt);
};

inline std::atomic<uint64_t> g_vtxPartLabelCounter{1};
inline uint64_t HleGxState::NextVtxPartLabel() noexcept {
    return g_vtxPartLabelCounter.fetch_add(1, std::memory_order_relaxed);
}

struct TexCopyState {
    uint16_t srcLeft = 0;
    uint16_t srcTop = 0;
    uint16_t srcWidth = 0;
    uint16_t srcHeight = 0;
    uint16_t dstWidth = 0;
    uint16_t dstHeight = 0;
    uint32_t dstFormat = 0;
    uint32_t dstMipmap = 0;
};

// --- Display list recording state (audit F2) ---
// HleFifoWrite owns a shadow cursor instead of re-reading guest memory per FIFO write (was
// 2 reads/write, up to 9 with a list open). Safe only because nothing outside the GX HLE
// touches the guest words it shadows (GXData+0x5F8, kDl*Addr); flushed back to guest memory
// when the list ends so guest-visible state stays correct.
struct GxDisplayListState {
    uint32_t base = 0;
    uint32_t size = 0;
    uint32_t writePtr = 0;
    uint32_t count = 0;
    bool active = false;
};
extern GxDisplayListState g_dlRecordState;

// IsDisplayListActive() is defined below t_gxDrawWorker.

// Mirrors GX__BeginDisplayList_HLE's guest-side initialization.
void BeginDisplayListRecording(uint32_t listAddr, uint32_t sizeBytes);
void RegisterAuroraDisplayList(uint32_t addr, uint32_t size);
bool IsAuroraDisplayList(uint32_t addr, uint32_t size);
bool SpmHostDisplayList(const uint8_t* list, uint32_t n, const uint8_t*& data, uint32_t& size);
bool SpmAuroraDlRecording();
void SpmRecordRawVertexDisplayList();
bool SpmDumpFrame();
void SpmBBoxClear();
void SpmBBoxRead(uint16_t& l, uint16_t& t, uint16_t& r, uint16_t& b);
void SpmBBoxVertexMatrix(uint32_t index);
void SpmBBoxPosition(const float* p, int count);
// Flushes the shadow cursor/count back into guest memory and stops recording.
void EndDisplayListRecording();

// --- Helper Functions ---
void WriteDisplayListData(uint32_t val, uint32_t sizeBytes);
extern "C" void GX_HLE_FlushDirectFifo();
extern "C" void aurora_submit_guest_fifo(const uint8_t* data, uint32_t size);
extern "C" void aurora_flush_guest_fifo();
void BeginNextAuroraFrameWithRetry(std::chrono::milliseconds timeout = std::chrono::milliseconds(100));
void EnsureAuroraFrameActive();
// A thread_local with a constant initializer, declared so: other translation units then access it directly instead
// of through a TLS wrapper call that checks for a dynamic initializer (as g3d_native.h).
#ifndef MKW_TLS_CONSTINIT
#if defined(__clang__)
#define MKW_TLS_CONSTINIT [[clang::require_constant_initialization]]
#elif defined(__GNUC__) && __GNUC__ >= 10
#define MKW_TLS_CONSTINIT __constinit
#else
#define MKW_TLS_CONSTINIT
#endif
#endif
// This thread is the draw worker replaying deferred native draws (hle/g3d_native.cpp, G3D_NATIVE_ASYNC=2): it makes no
// guest writes (the game thread makes them when it records) and never begins a frame (the game thread's is active).
MKW_TLS_CONSTINIT extern thread_local bool t_gxDrawWorker;
// A display list being recorded (GXBeginDisplayList .. GXEndDisplayList) belongs to the game thread. The draw worker
// is still replaying draws deferred before the list began: their packets go to its job, never into the list. (Before,
// it wrote into the list through g_dlRecordState's plain cursor at the same time as the game thread; on ARM it could
// also see `active` set with the previous list's base/size/writePtr.)
inline bool IsDisplayListActive() noexcept { return !t_gxDrawWorker && g_dlRecordState.active; }
// The vertex-state carry (g3d_native.cpp, G3D_NATIVE_ASYNC=2): after a deferred native draw this thread's HLE vertex
// state (g_hleGxState's vertex fields: descriptors, formats, arrays) and Aurora's vertex descriptor/format shadow are
// stale - the draw worker holds them - until something reads or writes them here: the GX entry points of the files
// that touch them (gx_vertex_state_overrides.h) and the FIFO write path rebuild them first, from the worker's state
// after its last job (GX_HLE_MaterializeVertexStateSlow, which waits for that job). Not while a native draw is being
// recorded: its GX calls are recorded, not run.
MKW_TLS_CONSTINIT extern thread_local bool t_gxVtxPending;
// Aurora's producer FIFO append: aurora-main/lib/gx/fifo.hpp write_data, the function every GX_WRITE_* expands to,
// over the same per-thread buffer (declared here as there), for HLE paths that emit a whole packet's bytes at once
// (gx_lighting.cpp light loads, gx_fifo.cpp raw begins): the same bytes as the GX_WRITE_* sequence they replace.
namespace aurora::gx::fifo {
namespace detail {
MKW_TLS_CONSTINIT extern thread_local uint8_t* sBufferData;
MKW_TLS_CONSTINIT extern thread_local uint32_t sBufferSize;
MKW_TLS_CONSTINIT extern thread_local uint32_t sBufferCapacity;
MKW_TLS_CONSTINIT extern thread_local bool sInDisplayList;
MKW_TLS_CONSTINIT extern thread_local uint8_t* sDlBuffer;
MKW_TLS_CONSTINIT extern thread_local uint32_t sDlSize;
MKW_TLS_CONSTINIT extern thread_local uint32_t sDlWritePos;
}  // namespace detail
void write_data_grow(const void* data, uint32_t length);
}  // namespace aurora::gx::fifo
inline void GxAuroraFifoWrite(const void* data, uint32_t length) {
    namespace d = aurora::gx::fifo::detail;
    if (!d::sInDisplayList) {
        if (d::sBufferSize + length <= d::sBufferCapacity) {
            std::memcpy(d::sBufferData + d::sBufferSize, data, length);
            d::sBufferSize += length;
            return;
        }
        aurora::gx::fifo::write_data_grow(data, length);
    } else if (d::sDlWritePos + length <= d::sDlSize) {
        std::memcpy(d::sDlBuffer + d::sDlWritePos, data, length);
        d::sDlWritePos += length;
    }
}
// GX_RAW_BEGIN (gx_fifo.cpp): 0 off, 1 on (default), 2 check - the packet paths above draw the old way and compare.
int GxRawPacketMode();
void GxNoteLightPacketCheck(bool same);  // the stats line's light-packet comparisons (check mode)
extern uint64_t g_gxLightPackets;        // light loads written as one packet (game thread; the stats line)
extern uint64_t g_gxBeginPublishSkips;   // GX__Begin_HLE publications found already in place (gx_vertex.cpp)
extern uint64_t g_gxTexMtxPackets;       // texture-matrix loads written as one packet (gx_transform.cpp; game thread)
void GxNoteTexMtxPacketCheck(bool same);  // check mode's texture-matrix packet comparisons

// GX__Begin_HLE's publication of the vertex state to Aurora (gx_vertex.cpp), for the begin's first vertex store
// (gx_fifo.cpp HleFifoWrite), which publishes again before GXBegin: (vertex-state generation << 8 | format << 1 | 1)
// as published in an active frame; 0: none since (cleared at the store, and where a saved state is loaded back).
MKW_TLS_CONSTINIT extern thread_local uint64_t t_gxBeginPublished;
// GX__Begin_HLE's remembered publication (gx_vertex.cpp ApplyAuroraVtxStateForBegin) is valid: cleared where a saved
// vertex state is loaded back (its generation number then comes from elsewhere).
MKW_TLS_CONSTINIT extern thread_local bool t_gxBeginPublishMemoValid;
// Why the game thread took the vertex state back (counted per reason, g3d_native.cpp's carry stats line).
enum GxTakeBackReason : int {
    kTakeBackEntry,       // a GX entry thunk or named override of the vertex files, a display-list call
    kTakeBackBegin,       // GXBegin whose draw needs vertex state this thread has not rewritten
    kTakeBackFifoDraw,    // the same for a draw command in FIFO bytes
    kTakeBackFifoCp,      // a CP register write in FIFO bytes
    kTakeBackFifoIndexed, // an indexed XF load (reads the matrix arrays) in FIFO bytes
    kTakeBackFifoList,    // a display-list call in FIFO bytes
    kTakeBackNativeDraw,  // a native draw replayed here, or deferred after this thread rewrote vertex state
    kTakeBackLogFull,     // the rewrite log reached its bound
    kTakeBackReasons
};
extern "C" void GX_HLE_MaterializeVertexStateSlow(int reason);
inline void GX_HLE_MaterializeIfPending(GxTakeBackReason reason = kTakeBackEntry) {
    if (__builtin_expect(t_gxVtxPending, 0) && !g3dn::g_recOn) GX_HLE_MaterializeVertexStateSlow(reason);
}
// Rewrite tracking (gx_fifo.cpp): while the vertex state is pending, the setters below write this thread's stale copy
// and note which parts they rewrote - descriptors per attribute, formats per format and attribute, the current format
// - with their Aurora calls logged, instead of taking the state back. A draw whose parts are all rewritten needs no
// take-back (GxCarryCanDraw). The take-back that does come rebuilds the state the jobs left, replays the logged Aurora
// calls on it and puts the rewritten parts back: the state sequential execution would have.
bool GxCarryRewriting();  // pending, not recording: the next vertex-state write is tracked (room made in the log)
void GxCarryNoteDesc(uint32_t attrMask);
void GxCarryNoteFmt(uint32_t fmt, uint32_t attrMask);
void GxCarryNoteCurFmt();
void GxCarryCountDraw();  // a draw issued here (counted while the state is pending: it needed no take-back)
void GxCarryLogClear();
void GxCarryLogDesc(uint32_t attr, uint32_t type);
void GxCarryLogFmt(uint32_t fmt, uint32_t attr, uint32_t cnt, uint32_t type, uint32_t frac);
// All descriptors rewritten, none indexed, and the formats of the enabled attributes in `fmt` rewritten: what a draw
// with this format reads of the vertex state is this thread's own.
bool GxCarryCanDraw(uint32_t fmt);
// Override thunks of the vertex files whose function handles the carry itself (rewrite tracking) or touches no vertex
// state: the thunk does not take the state back (gx_vertex_state_overrides.h).
template <auto Fn>
struct GxThunkSkipsTakeBack {
    static constexpr bool value = false;
};
#define GX_THUNK_SKIPS_TAKEBACK(fn) \
    template <>                     \
    struct GxThunkSkipsTakeBack<&fn> { static constexpr bool value = true; }

GXColor DecodeGxColor(uint32_t colorWord);
void WriteGuestFloat(uint32_t addr, float value, const char* label = nullptr);
void* GuestToHostPtr(uint32_t addr, size_t len = 0);
void WriteGuest32(uint32_t addr, uint32_t value, const char* label = nullptr);

static inline bool IsMatrixIndexAttr(GXAttr attr) noexcept {
    return attr == GX_VA_PNMTXIDX ||
           (attr >= GX_VA_TEX0MTXIDX && attr <= GX_VA_TEX7MTXIDX);
}

static inline uint32_t DecodeCpArrayBaseGuestAddress(uint32_t value) noexcept {
    constexpr uint32_t kWiiCpPhysicalAddressMask = 0x1fffffffu;
    const uint32_t physical = value & kWiiCpPhysicalAddressMask;
    if (physical == 0) {
        return 0;
    }
    if (Memory::Contains(physical, 1)) {
        return physical;
    }

    const uint32_t cached = physical | 0x80000000u;
    if (Memory::Contains(cached, 1)) {
        return cached;
    }

    const uint32_t uncached = physical | 0xC0000000u;
    if (Memory::Contains(uncached, 1)) {
        return uncached;
    }

    return cached;
}

bool IsKnownTexFormat(uint32_t fmt);
bool IsPaletteTexFormat(uint32_t fmt);
bool IsKnownTlutFormat(uint32_t fmt);
bool ValidateTlutData(uint32_t objAddr, const TlutObjMeta& meta);

TexObjMeta& GetTexObjMeta(uint32_t addr);
TexObjMeta& GetTexObjMetaForWrite(uint32_t addr, const TexObjMeta& next);  // queues the interval patch only if needed
TexObjMeta& GetTexObjMetaForImageWrite(uint32_t addr, uint32_t dataAddr, uint16_t width, uint16_t height,
                                       uint32_t format, bool mipmap);
TexObjMeta& GetTexObjMetaForMaxLodWrite(uint32_t addr, float maxLod);
TexObjMeta& GetTexObjMetaKeepingInterval(uint32_t addr);                    // for writes outside the interval fields
TexObjMeta ExtractTexObjMetaFromGuest(uint32_t addr);
bool TryGetOrExtractTexObjMeta(uint32_t addr, TexObjMeta& outMeta);
TlutObjMeta& GetTlutObjMeta(uint32_t addr);
GXTexObj* GetHostTexObj(uint32_t addr);
GXTexObj* TryGetHostTexObj(uint32_t addr);
// The texobj table's slot for a guest GXTexObj, or nullptr; read only (gx_texture.cpp's repeated-load check).
const TexObjSlot* FindTexObjSlotForPlan(uint32_t addr);
GXTexObj* CreateHostTexObj(uint32_t addr);
void MarkHostTexObjConstructed(uint32_t addr);
void MarkTexObjsDirtyForRange(uint32_t addr, uint32_t size);
// Invalidates GPU-only GXCopyTex results when guest CPU writes are made visible
// over their destination. This is the allocation-reuse generation boundary
// for copy textures; it must be called for every data-cache store/flush range.
void InvalidateEfbCopyDestinationsForRange(uint32_t addr, uint32_t size);
// Whether that call would look past its page test (a page holding a copy destination in the range).
bool EfbCopyPagesTouched(uint32_t addr, uint32_t size);
// Before a data-cache op on a copy destination: downloads still-pending GPU copies there into RAM.
void DownloadEfbCopiesForRange(uint32_t addr, uint32_t size);
// The early present (gx_copy.cpp): a BP write parsed from the FIFO (the frame end's draw sync token), and the guest's
// GXFlush after it, where the frame's picture is presented.
void GX_HLE_NoteDrawSyncToken(uint32_t bpWord);
void GX_HLE_FrameEndFlush();
GXTlutObj* CreateHostTlutObj(uint32_t addr);
void MarkHostTlutObjConstructed(uint32_t addr);
GXTlutObj* GetHostTlutObj(uint32_t addr);
void MarkTlutObjsDirtyForRange(uint32_t addr, uint32_t size);
// Call (holding g_tlutObjGuard) when an init changes a TLUT's data range, format or size.
void NoteTlutObjRangeChangedLocked();
// One-stop invalidation for DMA-class host-side writes into guest RAM (DVD
// reads, DCZeroRange, LC stores): texobjs + TLUTs + EFB copies + display
// lists. extern "C" so HLE modules outside the GX layer can declare it without
// pulling in this header.
extern "C" void GxNotifyGuestRamDmaWrite(uint32_t addr, uint32_t size);

void HleFifoWrite(u32 val, uint32_t sizeBytes);
void SubmitAttribute(GXAttr attr, float* comps, const VtxAttrFmt& fmt, const u32* rawComps = nullptr);
void SubmitIndexedAttribute(GXAttr attr, uint32_t index);

static inline int GetCompSizeBytes(GXCompType type) {
    switch (type) {
    case GX_U8: case GX_S8: return 1;
    case GX_U16: case GX_S16: return 2;
    case GX_F32: return 4;
    default: return 1;
    }
}

// ReadArrayComp (guest vertex array -> float) now lives in gx_stream_common.h
// as GxStream::ReadArrayComp, next to the single fixed-point conversion table
// its display-list and FIFO counterparts share.

MKW_TLS_CONSTINIT extern thread_local HleGxState g_hleGxState;
// Set once the guest (or a default-injection site) has published an alpha
// compare to aurora; the only consumer is GxStream::EnsureDefaultGxAlphaCompare.
extern bool g_alphaCompareValid;
MKW_TLS_CONSTINIT extern thread_local std::array<BoundTexInfo, 8> g_boundTexMaps;  // per producer thread, as g_hleGxState
extern TexCopyState g_texCopyState;

// The guards of the GX object tables below (texture objects, TLUT objects; guest_thread_guard.h). Everything that reads
// or writes these tables runs on the guest CPU's host thread: the GX HLE entry points and the DMA-write notifications
// (DVD, SD and NAND reads, cache ops, locked-cache DMA), all called from guest code. As std::mutexes they were ~700
// lock/unlock pairs a frame in P+ Training, ~1% of that thread: each waited for the store buffer to drain behind the
// DMA copy before it.
extern GuestThreadGuard g_texObjGuard;
extern GuestThreadGuard g_tlutObjGuard;
// Guest GXTexObj address -> decoded metadata + host object. std::unordered_map
// rather than absl::flat_hash_map because the runtime target does not link
// absl, and because callers (gx_texture.cpp) hold an iterator across an insert
// that happens on another key: unordered_map keeps references valid across a
// rehash, an open-addressed table would not.
extern std::unordered_map<uint32_t, TexObjSlot> g_TexObjMeta;
extern std::map<uint32_t, TlutObjMeta> g_TlutObjMeta;
