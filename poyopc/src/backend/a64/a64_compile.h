// PoyoPC AArch64 backend internals: the region compiler and the stub emitter (a64_compile.cpp, a64_stubs.cpp).
#pragma once

#include "backend/a64/a64_backend.h"
#include "backend/a64/a64_emitter.h"

#include <string>
#include <vector>

namespace poyopc::a64 {

// Relocation symbols (backend::Reloc::symbol) of Abs64 references: which host function the movz/movk sequence holds.
enum class Sym : uint32_t {
    Lookup, Hook, Interp, Helper, SlowStore, Dcbz, Invalidate, PsqLoad, PsqStore, PsqUnpackF64, PsqUnpackF32,
    PsqPackF64, PsqPackF32, SyncFpEnv, SingleToDouble, DoubleToSingle, F64Op, PairOp, PairCmp, CmpF,
};

// Shared helper stubs (StubOffsets::helpers[...]).
enum HelperStub : uint32_t {
    // bl, w16 = the guest address, x17 = the value in host order (its low 1 / 2 / 4 / 8 bytes stored big-endian): a
    // complete store (PoyoThunkStore: both pages' policy, slow path, dirty marks). Preserves x0-x11, x19-x29 and
    // v0-v31 (whole); clobbers x12-x17, x30 and the flags.
    kStubStore1,
    kStubStore2,
    kStubStore4,
    kStubStore8,
    // bl, w16 = n: PoyoRtGqrWrite(state, n) (jit_abi.h "GQR table"); preserves what the store helper preserves.
    kStubGqrWrite,
    // Quantized loads / stores whose GQR is only known at run time (a64_psq_stubs.cpp), W=0 and W=1. Clobber x12-x17,
    // v27-v31 and the flags (x30: the bl); every allocatable register survives.
    //   load:  bl, w16 = canonical address, w17 = the GQR value -> v31 = the pair
    //   store: bl, w16 = guest address, w17 = the GQR value, v31 = the pair (the complete store, slow paths too)
    kStubPsqLoad0,
    kStubPsqLoad1,
    kStubPsqStore0,
    kStubPsqStore1,
    // b / br, w0 = a pc outside the fetchable range (jit_abi.h "fetch exit"): leave as HostExit Invalid at it.
    kStubFetchExit,
    // bl, w16 = entryPc: PoyoRtPromote(state, pc) at region entry (no allocatable registers live).
    kStubPromote,
    kStubCount
};
static_assert(kStubCount <= 16);

// A position in emitted code that depends on where the code lands.
struct Patch {
    enum Kind : uint8_t {
        Adrp,      // ADRP at pos, LDRB / ADD with the low 12 bits at pos + 4; target = data arena + aux
        StubB26,   // B at pos to code-arena offset aux
    };
    Kind kind;
    uint32_t pos;
    uint32_t aux;
};

struct RegionCode {
    Emitter e;
    std::vector<Patch> patches;
    std::vector<backend::Reloc> relocs;  // Abs64 entries (positions relative to the region start)
};

// Emits one region into out.e (positions relative to its first word). `far`: long forms for every label branch.
bool CompileRegion(const ir::Function& f, const ir::Allocation& a, const backend::RegionEnv& env,
                   const A64Options& options, uint64_t codeCapacity, bool far, RegionCode& out, std::string* error);

// Emits the stubs (jit_abi.h order, compile stub first) into `e` as if placed at code-arena offset 0.
bool EmitStubCode(const backend::RuntimeSymbols& symbols, Emitter& e, backend::StubOffsets& out, std::string* error);
// The kStubPsq* helpers (a64_psq_stubs.cpp), appended at e's position; out.helpers[kStubStore*] must be set.
void EmitPsqStubs(Emitter& e, backend::StubOffsets& out);

}  // namespace poyopc::a64
