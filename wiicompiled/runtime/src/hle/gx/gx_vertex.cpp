#include <fstream>
// gx_vertex.cpp - Vertex Descriptor and Attribute Functions
#include "det_clock.h"
#include "gx_internal.h"
#include "gx_stream_common.h"
#include "fiber_manager.h"
#include "guest_interrupt_context.h"
#include "runtime_log.h"

#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "gx_vertex_state_overrides.h"  // last: this file's entry points touch the HLE vertex state

namespace {
uint32_t CanonicalVtxAttr(uint32_t attr) {
    return attr == GX_VA_NBT ? GX_VA_NRM : attr;
}

// There is deliberately no indexed-aurora path here. The immediate begin path
// streams vertex data incrementally, and aurora's indexed-array upload must
// precede the draw carrying the max-index bounds, which cannot be known without
// buffering the whole primitive. Indexed attributes are therefore expanded into
// the packed direct stream below (GX_INDEX8/16 -> GX_DIRECT).
constexpr GxStream::AuroraVtxPublishOptions kBeginPublish{/*includeNbt=*/false,
                                                          /*fmtLoopFirst=*/static_cast<int>(GX_VA_POS),
                                                          /*fmtLoopLast=*/static_cast<int>(GX_VA_TEX7)};
}  // namespace

extern "C" size_t GXShadowVtxBytes();        // aurora GXManage.cpp: Aurora's vertex descriptor/format shadow
extern "C" void GXShadowSaveVtx(void* out);
extern "C" void GXShadowSaveDirty(u32 out[2]);
extern "C" void GXShadowLoadDirty(const u32 in[2]);
namespace aurora::gx::worker {
bool enabled() noexcept;
bool on_gx_thread() noexcept;
}  // namespace aurora::gx::worker
namespace aurora::gx::fifo {
bool in_display_list();
}  // namespace aurora::gx::fifo

namespace {
// GX__Begin_HLE's publication, remembered. Effects quads (vanilla Training: 43 a frame, mostly one emitter's particles
// in a row) publish the same state begin after begin. A publication writes Aurora's descriptor and format fields from
// the HLE vertex state alone, so once it has run, running it again on the fields it left (and the same HLE state:
// same generation and format) writes the same values - a fixed point - and its only other effect is the dirty bits.
// With the GX thread on (Aurora's producer) or in a display list, GXSetVtxDescv / GXSetVtxAttrFmtv set them whatever
// changed (descriptors 8; formats 0x10 and the format's VAT bit: the begin's format list is never empty), so here they
// are set directly; while the vertex state is pending the publication is logged as before. Any other case, or other
// fields (something else wrote them since), publishes. The publication was ~0.37% of game-thread ops at 43 begins a
// frame (IBS: SETVCDATTR, GXSetVtxDescv, GXSetVtxAttrFmtv, the list building), ~800 instructions a begin.
struct BeginPublishMemo {
    uint32_t generation = 0;
    GXVtxFmt fmt = GX_VTXFMT0;
    uint8_t fields[256];  // GXShadowSaveVtx after the publication
};
BeginPublishMemo s_beginMemo;  // game thread (GX__Begin_HLE)

void ApplyAuroraVtxStateForBegin(GXVtxFmt fmt) {
    static const size_t kFieldBytes = GXShadowVtxBytes();
    const bool canRemember = kFieldBytes <= sizeof(s_beginMemo.fields) && static_cast<uint32_t>(fmt) < GX_MAX_VTXFMT;
    if (canRemember && t_gxBeginPublishMemoValid && s_beginMemo.generation == g_hleGxState.vtxStateGeneration &&
        s_beginMemo.fmt == fmt &&
        ((aurora::gx::worker::enabled() && !aurora::gx::worker::on_gx_thread()) || aurora::gx::fifo::in_display_list())) {
        uint8_t now[sizeof(s_beginMemo.fields)];
        GXShadowSaveVtx(now);
        if (std::memcmp(now, s_beginMemo.fields, kFieldBytes) == 0) {
            u32 dirty[2];
            GXShadowSaveDirty(dirty);
            dirty[0] |= 0x8u | 0x10u;
            dirty[1] |= 1u << static_cast<uint32_t>(fmt);
            GXShadowLoadDirty(dirty);
            ++g_gxBeginPublishSkips;
            if (__builtin_expect(t_gxVtxPending, 0) && !g3dn::g_recOn) {
                GXVtxDescList descs[27];
                GXVtxAttrFmtList fmts[27];
                int n = 0, m = 0;
                GxStream::BuildAuroraVtxPublishLists(fmt, kBeginPublish, descs, n, fmts, m);
                GxCarryLogPublish(fmt, descs, n, fmts, m);
            }
            return;
        }
    }
    GxStream::PublishAuroraVtxState(fmt, kBeginPublish);
    t_gxBeginPublishMemoValid = canRemember;
    if (canRemember) {
        s_beginMemo.generation = g_hleGxState.vtxStateGeneration;
        s_beginMemo.fmt = fmt;
        GXShadowSaveVtx(s_beginMemo.fields);
    }
}
}  // namespace

// ============================================================================
// Vertex Descriptor
// ============================================================================

// The vertex-state setters (also reached directly: native_cpu_calls.inc). While the state is pending (the vertex-state
// carry, gx_internal.h) they write this thread's stale copy and note the rewrite instead of taking the state back; the
// layout hash is then invalidated unconditionally (the old value compared against is stale).
extern "C" void GX__ClearVtxDesc_HLE() {
    const bool rewriting = GxCarryRewriting();
    bool changed = false;
    for(int i=0; i<26; ++i){
        changed |= g_hleGxState.vtxDesc[i] != GX_NONE;
        g_hleGxState.vtxDesc[i]=GX_NONE;
    }
    if (changed || rewriting) g_hleGxState.InvalidateVtxLayoutParts(HleGxState::kVtxPartDesc);
    // GXClearVtxDesc resets descriptors only; array base/stride state persists.
    GXClearVtxDesc();
    if (rewriting) {
        GxCarryNoteDesc((1u << 26) - 1u);
        GxCarryLogClear();
    }
}
GX_THUNK_SKIPS_TAKEBACK(GX__ClearVtxDesc_HLE);
PPC_NATIVE_OVERRIDE_VOID(801efb10, GX__ClearVtxDesc_HLE, (), ());

extern "C" void GX__SetVtxDesc_HLE(uint32_t a, uint32_t t) {
    const bool rewriting = GxCarryRewriting();
    const uint32_t attr = CanonicalVtxAttr(a);
    if(attr>=26||attr==GX_VA_NULL) return;
    const GXAttrType oldType = g_hleGxState.vtxDesc[attr];
    g_hleGxState.vtxDesc[attr]=(GXAttrType)t;
    if (a == GX_VA_NBT) {
        g_hleGxState.vtxDesc[GX_VA_NBT] = GX_NONE;
    }
    if (rewriting) GxCarryNoteDesc((1u << attr) | (a == GX_VA_NBT ? 1u << GX_VA_NBT : 0u));
    if (g_hleGxState.vtxDesc[attr] != oldType || rewriting) {
        g_hleGxState.InvalidateVtxLayoutParts(HleGxState::kVtxPartDesc);
    }
    if(IsMatrixIndexAttr((GXAttr)attr)) return;
    const GXAttrType auroraType = (t==GX_INDEX8||t==GX_INDEX16)?GX_DIRECT:(GXAttrType)t;
    GXSetVtxDesc((GXAttr)a, auroraType);
    if (rewriting) GxCarryLogDesc(a, auroraType);
}
GX_THUNK_SKIPS_TAKEBACK(GX__SetVtxDesc_HLE);
PPC_NATIVE_OVERRIDE_VOID(801ef280, GX__SetVtxDesc_HLE, (uint32_t a, uint32_t t), (a, t));

extern "C" void GX__SetVtxDescv_HLE(uint32_t la) {
    if(!la) return; uint32_t p=la;
    while(true){
        uint32_t a=Memory::Read32(p);
        if(a==0xFFu) break;
        GX__SetVtxDesc_HLE(a, Memory::Read32(p+4));
        p+=8;
    }
}
GX_THUNK_SKIPS_TAKEBACK(GX__SetVtxDescv_HLE);  // GX__SetVtxDesc_HLE per entry
PPC_NATIVE_OVERRIDE_VOID(801ef4e4, GX__SetVtxDescv_HLE, (uint32_t la), (la));

extern "C" void GX__GetVtxDesc_HLE(uint32_t a, uint32_t tp) {
    GXAttrType type = GX_NONE;
    const uint32_t attr = CanonicalVtxAttr(a);
    if (attr < GX_VA_MAX_ATTR && attr != GX_VA_NULL) {
        type = g_hleGxState.vtxDesc[attr];
    }
    if (tp) {
        Memory::Write32(tp, static_cast<uint32_t>(type));
    }
}
PPC_NATIVE_OVERRIDE_VOID(801ef8cc, GX__GetVtxDesc_HLE, (uint32_t a, uint32_t tp), (a, tp));

extern "C" void GX__GetVtxDescv_HLE(uint32_t la) {
    if (!la) {
        return;
    }

    uint32_t p = la;
    for (uint32_t a = GX_VA_PNMTXIDX; a <= GX_VA_TEX7; ++a) {
        Memory::Write32(p, a);
        Memory::Write32(p + 4, static_cast<uint32_t>(g_hleGxState.vtxDesc[a]));
        p += 8;
    }
    Memory::Write32(p, GX_VA_NBT);
    Memory::Write32(p + 4, static_cast<uint32_t>(g_hleGxState.vtxDesc[GX_VA_NRM]));
    p += 8;
    Memory::Write32(p, GX_VA_NULL);
}
PPC_NATIVE_OVERRIDE_VOID(801efa80, GX__GetVtxDescv_HLE, (uint32_t la), (la));

// ============================================================================
// Vertex Attribute Format
// ============================================================================

extern "C" void GX__SetVtxAttrFmt_HLE(uint32_t vf, uint32_t a, uint32_t c, uint32_t t, uint32_t fr) {
    const bool rewriting = GxCarryRewriting();
    const uint32_t attr = CanonicalVtxAttr(a);
    if(vf<8&&attr<26){
        const VtxAttrFmt oldFmt = g_hleGxState.vtxAttrFmt[vf][attr];
        g_hleGxState.vtxAttrFmt[vf][attr].cnt=(GXCompCnt)c;
        g_hleGxState.vtxAttrFmt[vf][attr].type=(GXCompType)t;
        g_hleGxState.vtxAttrFmt[vf][attr].frac=(u8)fr;
        if (a == GX_VA_NBT) {
            g_hleGxState.vtxAttrFmt[vf][GX_VA_NBT] = {};
        }
        if (rewriting) GxCarryNoteFmt(vf, (1u << attr) | (a == GX_VA_NBT ? 1u << GX_VA_NBT : 0u));
        const auto& newFmt = g_hleGxState.vtxAttrFmt[vf][attr];
        if (oldFmt.cnt != newFmt.cnt || oldFmt.type != newFmt.type || oldFmt.frac != newFmt.frac || rewriting) {
            g_hleGxState.InvalidateVtxLayoutParts(HleGxState::VtxPartFmt(vf));
        }
    }
    if (vf >= GX_MAX_VTXFMT || a < GX_VA_POS || a >= GX_VA_MAX_ATTR) {
        return;
    }
    GXSetVtxAttrFmt((GXVtxFmt)vf, (GXAttr)a, (GXCompCnt)c, (GXCompType)t, (u8)fr);
    if (rewriting) GxCarryLogFmt(vf, a, c, t, fr);
}
GX_THUNK_SKIPS_TAKEBACK(GX__SetVtxAttrFmt_HLE);
PPC_NATIVE_OVERRIDE_VOID(801efb44, GX__SetVtxAttrFmt_HLE, (uint32_t vf, uint32_t a, uint32_t c, uint32_t t, uint32_t fr), (vf, a, c, t, fr));

extern "C" void GX__SetVtxAttrFmtv_HLE(uint32_t vf, uint32_t la) {
    if(!la) return; uint32_t p=la;
    while(true){
        uint32_t a=Memory::Read32(p);
        if(a==0xFFu) break;
        GX__SetVtxAttrFmt_HLE(vf, a, Memory::Read32(p+4), Memory::Read32(p+8), Memory::Read8(p+12));
        p+=16;
    }
}
GX_THUNK_SKIPS_TAKEBACK(GX__SetVtxAttrFmtv_HLE);  // GX__SetVtxAttrFmt_HLE per entry
PPC_NATIVE_OVERRIDE_VOID(801efce4, GX__SetVtxAttrFmtv_HLE, (uint32_t vf, uint32_t la), (vf, la));

extern "C" void GX__GetVtxAttrFmt_HLE(uint32_t vf, uint32_t a, uint32_t cp, uint32_t tp, uint32_t fp) {
    VtxAttrFmt fmt{};
    const uint32_t attr = CanonicalVtxAttr(a);
    if (vf < 8 && attr < GX_VA_MAX_ATTR && attr != GX_VA_NULL) {
        fmt = g_hleGxState.vtxAttrFmt[vf][attr];
    }
    if (cp) {
        Memory::Write32(cp, static_cast<uint32_t>(fmt.cnt));
    }
    if (tp) {
        Memory::Write32(tp, static_cast<uint32_t>(fmt.type));
    }
    if (fp) {
        Memory::Write8(fp, fmt.frac);
    }
}
PPC_NATIVE_OVERRIDE_VOID(801eff28, GX__GetVtxAttrFmt_HLE, (uint32_t vf, uint32_t a, uint32_t cp, uint32_t tp, uint32_t fp), (vf, a, cp, tp, fp));

extern "C" void GX__GetVtxAttrFmtv_HLE(uint32_t vf, uint32_t la) {
    if (!la) {
        return;
    }

    uint32_t p = la;
    for (uint32_t a = GX_VA_POS; a <= GX_VA_TEX7; ++a) {
        VtxAttrFmt fmt{};
        if (vf < 8) {
            fmt = g_hleGxState.vtxAttrFmt[vf][a];
        }
        Memory::Write32(p, a);
        Memory::Write32(p + 4, static_cast<uint32_t>(fmt.cnt));
        Memory::Write32(p + 8, static_cast<uint32_t>(fmt.type));
        Memory::Write8(p + 12, fmt.frac);
        p += 16;
    }
    Memory::Write32(p, GX_VA_NULL);
}
PPC_NATIVE_OVERRIDE_VOID(801f0194, GX__GetVtxAttrFmtv_HLE, (uint32_t vf, uint32_t la), (vf, la));

// ============================================================================
// Vertex Arrays
// ============================================================================

extern "C" void GX__SetArray_HLE(uint32_t a, uint32_t ba, uint32_t str) {
    G3D_REC_HLE(g3dn::kRecSetArray, a, ba, str);
    const uint32_t attr = CanonicalVtxAttr(a);
    if (SpmDumpFrame()) RT_LOGF(RT_TAG_GX, "[drawdump] setarray %u base 0x%08X stride %u\n", attr, ba, str);
    if(attr<26){ g_hleGxState.vtxArray[attr].base=ba; g_hleGxState.vtxArray[attr].stride=str; }
}
PPC_NATIVE_OVERRIDE_VOID(801f0208, GX__SetArray_HLE, (uint32_t a, uint32_t ba, uint32_t str), (a, ba, str));

// Switch-artifact entry point for the same SDK function; forwards rather than
// repeating the body.
extern "C" void GX__SetArray_8016e1c4(uint32_t a, uint32_t b, uint32_t s) {
    GX_HLE_MaterializeIfPending();  // a named override, not a thunk: writes the HLE vertex arrays
    GX__SetArray_HLE(a, b, s);
}

// ============================================================================
// Texture Coordinate Generation
// ============================================================================

bool SpmAuroraDlRecording();
// The texture-coordinate, offset, line and point setters touch no vertex state: their thunks do not take it back.
extern "C" void GX__SetNumTexGens_HLE(uint32_t n) {
    GXSetNumTexGens((u8)n);
}
GX_THUNK_SKIPS_TAKEBACK(GX__SetNumTexGens_HLE);
PPC_NATIVE_OVERRIDE_VOID(801f0480, GX__SetNumTexGens_HLE, (uint32_t n), (n));

extern "C" void GX__SetTexCoordGen2_HLE(uint32_t dc, uint32_t f, uint32_t sp, uint32_t m, uint32_t n, uint32_t pm) {
    if (sp >= static_cast<uint32_t>(GX_MAX_TEXGENSRC)) {
        uint32_t pc = 0;
        uint32_t lr = 0;
        if (auto* cpu = TryGetCpuContext()) {
            pc = cpu->pc;
            lr = cpu->lr;
        }
        RT_LOGF(RT_TAG_GX,
                "GXSetTexCoordGen2 invalid src=%u dst=%u type=%u mtx=%u norm=%u post=%u PC=0x%08X LR=0x%08X\n",
                sp, dc, f, m, n, pm, pc, lr);
    }
    GXSetTexCoordGen2((GXTexCoordID)dc, (GXTexGenType)f, (GXTexGenSrc)sp, m, (GXBool)n, pm);
}
GX_THUNK_SKIPS_TAKEBACK(GX__SetTexCoordGen2_HLE);
PPC_NATIVE_OVERRIDE_VOID(801f0258, GX__SetTexCoordGen2_HLE, (uint32_t dc, uint32_t f, uint32_t sp, uint32_t m, uint32_t n, uint32_t pm), (dc, f, sp, m, n, pm));

extern "C" void GX__EnableTexOffsets_HLE(uint32_t coord, uint32_t lineEnable, uint32_t pointEnable) {
    GXEnableTexOffsets(static_cast<GXTexCoordID>(coord),
                       lineEnable ? GX_TRUE : GX_FALSE,
                       pointEnable ? GX_TRUE : GX_FALSE);
}
GX_THUNK_SKIPS_TAKEBACK(GX__EnableTexOffsets_HLE);
PPC_NATIVE_OVERRIDE_VOID(801f1330, GX__EnableTexOffsets_HLE, (uint32_t coord, uint32_t lineEnable, uint32_t pointEnable), (coord, lineEnable, pointEnable));

extern "C" void GX__SetLineWidth_HLE(uint32_t width, uint32_t texOffsets) {
    GXSetLineWidth(static_cast<u8>(width), static_cast<GXTexOffset>(texOffsets));
}
GX_THUNK_SKIPS_TAKEBACK(GX__SetLineWidth_HLE);
PPC_NATIVE_OVERRIDE_VOID(801f12ac, GX__SetLineWidth_HLE, (uint32_t width, uint32_t texOffsets), (width, texOffsets));

extern "C" void GX__SetPointSize_HLE(uint32_t pointSize, uint32_t texOffsets) {
    GXSetPointSize(static_cast<u8>(pointSize), static_cast<GXTexOffset>(texOffsets));
}
GX_THUNK_SKIPS_TAKEBACK(GX__SetPointSize_HLE);
PPC_NATIVE_OVERRIDE_VOID(801f12fc, GX__SetPointSize_HLE, (uint32_t pointSize, uint32_t texOffsets), (pointSize, texOffsets));

// ============================================================================
// Begin/End Drawing
// ============================================================================

namespace {
thread_local bool g_inGxBeginOrFifo = false;
thread_local std::chrono::steady_clock::time_point g_nextDeferredTimingPoll{};

void ServiceDeferredTimingDuringGxWork() {
    // Wall-clock driven, so where it lands in the guest's execution depends on host speed; the
    // deterministic mode (det_clock.h) delivers these events only at their virtual time.
    if (g_inGxBeginOrFifo || DetClock::Enabled()) {
        return;
    }

    const auto now = std::chrono::steady_clock::now();
    if (now < g_nextDeferredTimingPoll) {
        return;
    }
    g_nextDeferredTimingPoll = now + std::chrono::milliseconds(1);

    g_inGxBeginOrFifo = true;
    try {
        if (Fiber::GuestFiberManager::IsInitialized()) {
            // VI callbacks are what advance EGG::AsyncDisplay on NTSC/PAL60;
            // PAL50 uses an OS alarm. Keep both clocks moving while a slow
            // host frame is still being submitted, but defer fiber switches
            // and Aurora work until the native GX call has unwound.
            VI_HLE_ProcessRetracesDeferred(8);
            OS_HLE_ProcessAlarmsDeferred(8);
        } else if (TryGetCpuContext() != nullptr) {
            // Same interrupt isolation as the deferred paths above: this GX call
            // is mid-execution of a translated function, so the retrace
            // callbacks must not publish their registers into its context.
            GuestInterruptCallbackContext interrupt;
            VI_HLE_PollRetrace(interrupt.get());
        }
    } catch (...) {
        g_inGxBeginOrFifo = false;
        throw;
    }
    g_inGxBeginOrFifo = false;
}
}

uint32_t SpmPresentedFrames();
// drawdump.txt beside the exe: a presented-frame number, or "<scene> <frames>" for that many frames after the game
// first reports entering <scene> (NoteDrawDumpScene, fed from OSReport's "a -> b" scene lines).
static std::string g_drawDumpScene;
static int32_t g_drawDumpSceneOffset = 0;
static std::atomic<int32_t> g_drawDumpTarget{[] {
    std::ifstream in("drawdump.txt"); std::string first; in >> first;
    if (first.empty()) return -1;
    if (std::isdigit(static_cast<unsigned char>(first[0]))) return std::atoi(first.c_str());
    g_drawDumpScene = first; in >> g_drawDumpSceneOffset;
    return -1;
}()};
int32_t SpmDumpTarget() { return g_drawDumpTarget.load(std::memory_order_relaxed); }
void NoteDrawDumpScene(const std::string& scene) {
    static std::atomic<bool> fired{false};
    if (!g_drawDumpScene.empty() && scene == g_drawDumpScene && !fired.exchange(true)) {
        g_drawDumpTarget.store(static_cast<int32_t>(SpmPresentedFrames()) + g_drawDumpSceneOffset, std::memory_order_relaxed);
        RT_LOGF(RT_TAG_GX, "[drawdump] %s entered: dumping frame %d\n", scene.c_str(), SpmDumpTarget());
    }
}
bool SpmDumpFrame() {
    const int32_t t = SpmDumpTarget();
    if (t < 0) return false;
    const uint32_t f = SpmPresentedFrames();
    return f >= static_cast<uint32_t>(t) && f <= static_cast<uint32_t>(t) + 1;
}
// SPM bring-up: drawdump.txt beside the exe holds a frame number; that frame's GXBegin calls are logged.
static void SpmDumpBegin(uint32_t t, uint32_t vf, uint32_t nv) {
    const int32_t target = SpmDumpTarget();
    if (target < 0) return;
    const uint32_t frame = SpmPresentedFrames();
    if (frame < static_cast<uint32_t>(target) || frame > static_cast<uint32_t>(target) + 1) return;
    static int n = 0;
    if (n++ > 400) return;
    const auto& d = g_hleGxState.vtxDesc;
    RT_LOGF(RT_TAG_GX, "[drawdump] f%u begin prim 0x%02X fmt %u n %u desc pos%u nrm%u c0%u c1%u t0%u t1%u pnmi%u dl%d\n", frame, t, vf, nv,
            d[GX_VA_POS], d[GX_VA_NRM], d[GX_VA_CLR0], d[GX_VA_CLR1], d[GX_VA_TEX0], d[GX_VA_TEX1], d[GX_VA_PNMTXIDX],
            SpmAuroraDlRecording() ? 1 : 0);
}

extern "C" void GX__Begin_HLE(uint32_t t, uint32_t vf, uint32_t nv) {
    GX_HLE_SyncGuestProjection();
    // The vertex-state carry, here and not only in the thunk: also reached directly (native_cpu_calls.inc:
    // InvokeDirectCpu calls this by name). Without it a text quad (ms::CharWriter::PrintGlyph) began with a deferred
    // model's descriptors (a crash; an earlier take-back at a fog/Z-mode call used to hide it). No take-back
    // when everything the draw reads of the vertex state was rewritten here since it went pending (an effect or text
    // setup: GXClearVtxDesc, its descriptors and formats); the current format is then a rewrite of its own.
    if (t_gxVtxPending && !g3dn::g_recOn) {
        if (!GxCarryCanDraw(vf)) {
            GX_HLE_MaterializeVertexStateSlow(kTakeBackBegin);
        } else if (GxCarryRewriting()) {
            GxCarryNoteCurFmt();
        }
        GxCarryCountDraw();
    }
    t_gxBeginPublished = 0;
    SpmDumpBegin(t, vf, nv);
    SpmRecordRawVertexDisplayList();
    if(IsDisplayListActive()){
        WriteDisplayListData((u8)(t|vf), 1);
        WriteDisplayListData((u16)nv, 2);
        return;
    }
    ServiceDeferredTimingDuringGxWork();
    ApplyAuroraVtxStateForBegin(static_cast<GXVtxFmt>(vf));
    // For the first vertex store's publication (gx_fifo.cpp BeginPublicationCurrent); none outside an active frame
    // (the store begins one first).
    if (vf < GX_MAX_VTXFMT && g_auroraFrameActive.load(std::memory_order_acquire)) {
        t_gxBeginPublished = uint64_t{g_hleGxState.vtxStateGeneration} << 8 | uint64_t{vf} << 1 | 1u;
    }
    g_hleGxState.currentVtxFmt=(GXVtxFmt)vf; g_hleGxState.currentPrim=(GXPrimitive)t;
    g_hleGxState.vertsRemaining=nv; g_hleGxState.inBegin=true; g_hleGxState.auroraBeginCalled=false;
    g_hleGxState.fifoReadOffset = 0;
    g_hleGxState.fifoByteCount=0; g_hleGxState.ResetVertex();
}
GX_THUNK_SKIPS_TAKEBACK(GX__Begin_HLE);
PPC_NATIVE_OVERRIDE_VOID(801f1088, GX__Begin_HLE, (uint32_t t, uint32_t vf, uint32_t nv), (t, vf, nv));

extern "C" void GX__End_80044b30() { g_hleGxState.inBegin=false; GXEnd(); }

extern "C" void GX__End_80048c30() { GX__End_80044b30(); }

extern "C" void GX__DrawSphere_HLE(uint32_t numMajor, uint32_t numMinor) {
    constexpr uint32_t kAttrCount = 26;
    constexpr float kSphereRadius = 1.0f;
    constexpr float kPi = 3.14159265358979323846f;
    constexpr float kTwoPi = kPi * 2.0f;

    std::array<GXAttrType, kAttrCount> savedVtxDesc{};
    std::array<VtxAttrFmt, kAttrCount> savedFmt3{};
    for (uint32_t i = 0; i < kAttrCount; ++i) {
        savedVtxDesc[i] = g_hleGxState.vtxDesc[i];
        savedFmt3[i] = g_hleGxState.vtxAttrFmt[GX_VTXFMT3][i];
    }

    const bool hadTex0 = savedVtxDesc[GX_VA_TEX0] != GX_NONE;

    bool drawOpen = false;
    try {
        EnsureAuroraFrameActive();

        for (uint32_t i = 0; i < kAttrCount; ++i) {
            g_hleGxState.vtxDesc[i] = GX_NONE;
        }
        g_hleGxState.InvalidateVtxLayoutParts(HleGxState::kVtxPartDesc);
        GXClearVtxDesc();

        GX__SetVtxDesc_HLE(GX_VA_POS, GX_DIRECT);
        GX__SetVtxDesc_HLE(GX_VA_NRM, GX_DIRECT);
        GX__SetVtxAttrFmt_HLE(GX_VTXFMT3, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
        GX__SetVtxAttrFmt_HLE(GX_VTXFMT3, GX_VA_NRM, GX_NRM_XYZ, GX_F32, 0);
        if (hadTex0) {
            GX__SetVtxDesc_HLE(GX_VA_TEX0, GX_DIRECT);
            GX__SetVtxAttrFmt_HLE(GX_VTXFMT3, GX_VA_TEX0, GX_TEX_ST, GX_F32, 0);
        }

        const float majorStep = kPi / static_cast<float>(numMajor);
        const float minorStep = kTwoPi / static_cast<float>(numMinor);
        const float invRadius = 1.0f / kSphereRadius;

        for (uint32_t major = 0; major < numMajor; ++major) {
            const float major0 = static_cast<float>(major) * majorStep;
            const float major1 = major0 + majorStep;

            const float ring0 = kSphereRadius * std::sin(major0);
            const float ring1 = kSphereRadius * std::sin(major1);
            const float z0 = kSphereRadius * std::cos(major0);
            const float z1 = kSphereRadius * std::cos(major1);

            const uint16_t vertexCount = static_cast<uint16_t>(((numMinor + 1u) * 2u) & 0xFFFEu);
            GXBegin(GX_TRIANGLESTRIP, GX_VTXFMT3, vertexCount);
            drawOpen = true;

            const float nz0 = z0 * invRadius;
            const float nz1 = z1 * invRadius;

            for (uint32_t minor = 0; minor <= numMinor; ++minor) {
                const float minorAngle = static_cast<float>(minor) * minorStep;
                const float c = std::cos(minorAngle);
                const float s = std::sin(minorAngle);

                const float x1 = c * ring1;
                const float y1 = s * ring1;
                GXPosition3f32(x1, y1, z1);
                GXNormal3f32(x1 * invRadius, y1 * invRadius, nz1);
                if (hadTex0) {
                    GXTexCoord2f32(static_cast<float>(minor) / static_cast<float>(numMinor),
                                   static_cast<float>(major + 1u) / static_cast<float>(numMajor));
                }

                const float x0 = c * ring0;
                const float y0 = s * ring0;
                GXPosition3f32(x0, y0, z0);
                GXNormal3f32(x0 * invRadius, y0 * invRadius, nz0);
                if (hadTex0) {
                    GXTexCoord2f32(static_cast<float>(minor) / static_cast<float>(numMinor),
                                   static_cast<float>(major) / static_cast<float>(numMajor));
                }
            }
            GXEnd();
            drawOpen = false;
        }
    } catch (...) {
        if (drawOpen) {
            GXEnd();
            drawOpen = false;
        }
    }

    for (uint32_t i = 0; i < kAttrCount; ++i) {
        g_hleGxState.vtxDesc[i] = GX_NONE;
    }
    g_hleGxState.InvalidateVtxLayoutParts(HleGxState::kVtxPartDesc);
    GXClearVtxDesc();
    for (uint32_t attr = 0; attr < kAttrCount; ++attr) {
        const GXAttrType type = savedVtxDesc[attr];
        if (type != GX_NONE) {
            GX__SetVtxDesc_HLE(attr, static_cast<uint32_t>(type));
        }
    }
    for (uint32_t attr = GX_VA_POS; attr <= GX_VA_TEX7; ++attr) {
        const VtxAttrFmt& fmt = savedFmt3[attr];
        GX__SetVtxAttrFmt_HLE(GX_VTXFMT3, attr, static_cast<uint32_t>(fmt.cnt), static_cast<uint32_t>(fmt.type), fmt.frac);
    }
}
PPC_NATIVE_OVERRIDE_VOID(801f4980, GX__DrawSphere_HLE, (uint32_t numMajor, uint32_t numMinor), (numMajor, numMinor));

#include "gx_vertex_state_overrides_end.h"  // pairs with the include at the top (unity build)
