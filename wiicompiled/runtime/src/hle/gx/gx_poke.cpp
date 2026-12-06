// gx_poke.cpp - Remaining NSMBW GX helper (GXPoke* and GXAbortFrame now run translated via PE/CP MMIO).
#include "gpu_backend.h"
#include "gx_internal.h"

// GXGetCullMode(GXCullMode* mode): NSMBW reads it while building warning/message layouts.
extern "C" void GX__GetCullMode_801c5890(uint32_t modePtr) {
    if (modePtr != 0) {
        Memory::Write32(modePtr, GetGpuBackend().GetCullMode());
    }
}
