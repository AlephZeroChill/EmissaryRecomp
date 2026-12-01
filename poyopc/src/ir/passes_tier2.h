// Tier 2 IR optimization pipeline: global value numbering (dominator-tree GVN), natural-loop invariant code motion
// (LICM, including loop-invariant LoadGuard and non-aliasing guaranteed loads), cross-block guest memory load
// forwarding, 16/32-bit software byte-swap idiom folding, and aggressive store/load coalescing.
#pragma once

#include "ir/ir.h"

namespace poyopc::ir {

// Dominator-tree scoped global value numbering over pure ops (including LoadGuard, and FP ops when FP env is stable).
bool GlobalValueNumbering(Function& f);

// Natural-loop invariant code motion (hoists invariant LoadGuard, pure ALU/FP ops, and guaranteed loads in
// store-free loops into a dominating preheader).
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
// of each unhooked direct Call target and drops caller StoreReg ops for registers unconditionally written before read
// by the callee. Merges the relied-upon target prefix range into `f.code` so code patches or hooks invalidate `f`.
uint32_t EliminateDeadCallStores(Function& f, ReadGuestWordFn readWord, void* readUser, IsHookedPcFn isHooked = nullptr,
                                 void* hookUser = nullptr) noexcept;

// Runs the Tier 2 optimization pipeline (after RunDefaultPasses and GQR/SDA specialization/folding).
// When `specialized` is false (neither GQR, SDA, nor dead-call-store removal changed `f`), skips the redundant
// post-specialization cleanup loop. Does not split critical edges; ends with FuseCompareBranches.
void RunTier2Passes(Function& f, bool specialized = true);

}  // namespace poyopc::ir
