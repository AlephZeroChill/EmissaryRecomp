#include <filesystem>
#include "runtime_log.h"
// gx_pixel.cpp - Pixel Processing, Blending, and Fog
#include "gx_internal.h"

// ============================================================================
// Blend Mode
// ============================================================================

extern "C" void GX__SetBlendMode_HLE(uint32_t t, uint32_t s, uint32_t d, uint32_t op) {
    if (SpmDumpFrame()) RT_LOGF(RT_TAG_GX, "[drawdump] blend %u %u %u %u\n", t, s, d, op);
    GXSetBlendMode(static_cast<GXBlendMode>(t), static_cast<GXBlendFactor>(s),
                   static_cast<GXBlendFactor>(d), static_cast<GXLogicOp>(op));
}

extern "C" void GX__SetColorUpdate_HLE(uint32_t en) {
    GXSetColorUpdate(static_cast<GXBool>(en));
}

extern "C" void GX__SetAlphaUpdate_HLE(uint32_t en) {
    GXSetAlphaUpdate(static_cast<GXBool>(en));
}

// ============================================================================
// Z Buffer
// ============================================================================

extern "C" void GX__SetZMode_HLE(uint32_t ce, uint32_t f, uint32_t ue) {
    if (SpmDumpFrame()) RT_LOGF(RT_TAG_GX, "[drawdump] zmode %u %u %u\n", ce, f, ue);
    GXSetZMode(static_cast<GXBool>(ce), static_cast<GXCompare>(f), static_cast<GXBool>(ue));
}

extern "C" void GX__SetZCompLoc_HLE(uint32_t bt) {
    G3D_REC_HLE(g3dn::kRecSetZCompLoc, bt);
    GXSetZCompLoc(static_cast<GXBool>(bt));
}

// ============================================================================
// Pixel Format and Dither
// ============================================================================

extern "C" void GX__SetPixelFmt_HLE(uint32_t pf, uint32_t zf) {
    GXSetPixelFmt(static_cast<GXPixelFmt>(pf), static_cast<GXZFmt16>(zf));
}

extern "C" void GX__SetDither_HLE(uint32_t d) {
    GXSetDither(static_cast<GXBool>(d));
}

extern "C" void GX__SetDstAlpha_HLE(uint32_t en, uint32_t a) {
    GXSetDstAlpha(static_cast<GXBool>(en), static_cast<u8>(a));
}

// ============================================================================
// Fog and Alpha Compare
// ============================================================================

extern "C" void GX__SetFog_HLE(uint32_t t, float sz, float ez, float nz, float fz, uint32_t cp) {
    // The colour by value: nw4r passes a stack temporary, whose address depends on the caller's stack depth.
    G3D_REC_HLE(g3dn::kRecSetFog, t, g3dn::F32Bits(sz), g3dn::F32Bits(ez), g3dn::F32Bits(nz), g3dn::F32Bits(fz),
                g3dn::g_recOn ? Memory::Read32(cp) : 0u);
    GXSetFog((GXFogType)t, sz, ez, nz, fz, DecodeGxColor(Memory::Read32(cp)));
}
// The same with the colour word by value: the replay of a recorded native draw (g3d_native.cpp, G3D_NATIVE_ASYNC).
extern "C" void GX_HLE_SetFogHost(uint32_t t, float sz, float ez, float nz, float fz, uint32_t color) {
    GXSetFog((GXFogType)t, sz, ez, nz, fz, DecodeGxColor(color));
}

extern "C" void GX__SetAlphaCompare_HLE(uint32_t c0, uint32_t r0, uint32_t op, uint32_t c1, uint32_t r1) {
    if (SpmDumpFrame()) RT_LOGF(RT_TAG_GX, "[drawdump] alphacmp %u %u %u %u %u\n", c0, r0, op, c1, r1);
    g_alphaCompareValid = true;
    GXSetAlphaCompare((GXCompare)c0, (u8)r0, (GXAlphaOp)op, (GXCompare)c1, (u8)r1);
}

extern "C" void GX__SetZTexture_HLE(uint32_t op, uint32_t f, uint32_t b) { GXSetZTexture((GXZTexOp)op, (GXTexFmt)f, b); }

// ============================================================================
// Culling and Clipping
// ============================================================================

bool SpmAuroraDlRecording();
extern "C" void GX__SetCullMode_HLE(uint32_t m) {
    if (SpmDumpFrame()) RT_LOGF(RT_TAG_GX, "[drawdump] cull %u\n", m);
    GXSetCullMode(static_cast<GXCullMode>(m));
}

extern "C" void GX__SetCoPlanar_HLE(uint32_t en) { GXSetCoPlanar((GXBool)en); }

extern "C" void GX__SetClipMode_HLE(uint32_t m) { GXSetClipMode((GXClipMode)m); }
