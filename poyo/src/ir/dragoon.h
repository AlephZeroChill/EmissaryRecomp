// Dragoon (Tier 2) IR optimization passes: dominator-tree GVN, natural-loop LICM, cross-block guest memory
// forwarding, 16/32-bit software byte-swap folding, and interprocedural dead-on-call StoreReg elimination.
#pragma once

#include "ir/ir.h"

namespace poyo::ir {

// Dominator-tree scoped global value numbering over pure ops (and FP ops when the host FP environment is stable).
bool GlobalValueNumbering(Function& f);

// Natural-loop invariant code motion (hoists invariant pure ALU/FP ops and guaranteed loads in store-free loops into a
// dominating preheader).
bool HoistLoopInvariants(Function& f);

// Cross-block guest-memory redundant load elimination and provably-RAM store-to-load forwarding down dominating
// single-predecessor chains.
bool ForwardGuestMemoryCrossBlock(Function& f);

// Recognizes 32-bit and 16-bit software byte-swap sequences built from Load32/GLoad32/Load16/GLoad16 and replaces
// them with LoadRev32/GLoadRev32/LoadRev16/GLoadRev16 at the source load's program point.
bool FoldBswapLoads(Function& f);

// Reads one big-endian guest instruction word (already byte-swapped to host endianness) at `addr`.
using ReadGuestWordFn = bool (*)(void* user, uint32_t addr, uint32_t* outWord) noexcept;
using IsHookedPcFn = bool (*)(void* user, uint32_t pc);

// Interprocedural dead-on-call StoreReg elimination: inspects the straight-line entry prefix (up to 16 instructions)
// of each unhooked direct Call/Exit target and drops caller StoreReg ops for registers unconditionally written before
// read by the callee. Merges the relied-upon target prefix range into `f.code` so code patches or hooks invalidate `f`.
uint32_t EliminateDeadCallStores(Function& f, ReadGuestWordFn readWord, void* readUser, IsHookedPcFn isHooked = nullptr,
                                 void* hookUser = nullptr) noexcept;

// Runs the Dragoon (Tier 2) optimization passes after baseline simplification and GQR/SDA specialization.
// When `specialized` is false (neither GQR, SDA, nor dead-call-store removal changed `f`), skips the redundant
// post-specialization cleanup loop. Does not split critical edges; ends with FuseCompareBranches.
void RunDragoonPasses(Function& f, bool specialized = true);

}  // namespace poyo::ir
