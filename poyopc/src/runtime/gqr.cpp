// PoyoPC runtime: GQR specialization (gqr.h).
//
// Soundness proof. Every live native region with `(r.gqrMask >> n) & 1` was compiled (or installed from a worker /
// disk record via GqrHoldsLocked) assuming `State::gqr[n] == gqr_.value[n]` while GQRn was specialized (`known & ~dynamic`).
// The runtime maintains the following invariant whenever `mutex_` is not held:
//
//   Invariant (GQR-Running): for every activation `a` currently executing compiled code (`a.inCode == true`, counted in
//   `running_`) and every specialized GQRn, `a.state->gqr[n] == gqr_.value[n]` (except between a region's own StoreReg
//   of GQRn and its immediately following PoyoRtGqrWrite call, during which no region assuming GQRn can be entered:
//   the region itself uses its SSA value for GQRn, and StoreReg runs before every call, barrier and exit).
//
// Why this invariant suffices, and why suspended activations (fibers suspended in hooks, outer nested activations) need
// NOT force a GQR dynamic:
//   1. Suspended activations have `inCode == false` (not counted in `running_`). None of them can execute another
//      compiled instruction without first passing through DriveLookup, LookupFromCode, or HookFromCode, each of which
//      holds `mutex_`, waits out any reclaim (WaitWorldLocked / ReclaimWorldLocked), calls GqrSyncLocked(s), and then
//      calls EnterCodeLocked(e) in the SAME lock hold (zero TOCTOU window between checking `s.gqr` and incrementing
//      `running_`).
//   2. Whenever a GQRn changes (in GqrSyncLocked with `otherRunning = running_ > 0`, or in GqrWrite from compiled code
//      where `e.inCode == true` with `otherRunning = running_ > 1`):
//      - First, GqrChangedLocked kills every live native region whose `gqrMask` includes bit n (unpublishing its
//        dispatch entry and clearing its validity byte with release semantics). Any frame on any activation's host
//        stack (running or suspended) whose region assumed the old GQRn sees validity byte 0 upon return and
//        re-dispatches.
//      - If `otherRunning` is true, at least one OTHER activation `b` currently has `b.inCode == true` with
//        `b.state->gqr[n] == old_value != new_value`. Publishing a new assumed value would let `b` dispatch directly
//        into a region compiled for `new_value` without syncing; therefore GQRn becomes dynamic at once (table mask
//        cleared with release ordering; `b` safely finishes its current region because `b.state->gqr[n]` is still
//        `old_value`, and any subsequent dispatch / return compiles dynamically).
//      - If `otherRunning` is false, NO other activation is currently in compiled code (every other activation is
//        suspended at a C++ boundary and will run GqrSyncLocked before re-entering compiled code). Updating
//        `gqr_.value[n] = new_value` (until `changes[n]` reaches kGqrThrashLimit) therefore preserves (GQR-Running)
//        vacuously for all other activations and establishes it for the caller.
//   3. Two fibers that alternate with DIFFERENT values of GQRn are sound on every switch (each resuming fiber syncs
//      in HookFromCode, killing the previous fiber's specialized regions) and hit kGqrThrashLimit after 8 switches so
//      they stop invalidating each other, while all GQRs that fibers agree on (or only initialize once while other
//      fibers exist suspended in hooks) remain specialized.
#include "runtime/gqr.h"

#include "runtime/jit_abi.h"
#include "runtime/runtime.h"

namespace poyopc::rt {

namespace {

uint32_t* Table(ExecMemory& exec, const backend::StubOffsets& stubs) noexcept {
    return reinterpret_cast<uint32_t*>(exec.Data(stubs.gqrTable));
}

}  // namespace

void Runtime::GqrPublishLocked(uint32_t n) noexcept {
    const uint32_t seq = gqrSeq_.load(std::memory_order_relaxed);
    gqrSeq_.store(seq + 1u, std::memory_order_release);
    gqrValue_[n].store(gqr_.value[n], std::memory_order_relaxed);
    gqrKnown_.store(gqr_.known, std::memory_order_relaxed);
    gqrDynamic_.store(gqr_.dynamic, std::memory_order_relaxed);
    gqrSeq_.store(seq + 2u, std::memory_order_release);
    if (!backend_) return;
    uint32_t* t = Table(*exec_, stubs_);
    const uint8_t bit = static_cast<uint8_t>(1u << n);
    const bool tracked = (gqr_.known & bit) && !(gqr_.dynamic & bit);
    // Value before mask: when becoming dynamic (the only update possible while another thread is in compiled code),
    // gqr_.value[n] is unchanged and only the mask clears with release ordering. When changing value, no other
    // activation is running compiled code (otherRunning == false).
    __atomic_store_n(&t[2 * n], gqr_.value[n], __ATOMIC_RELAXED);
    __atomic_store_n(&t[2 * n + 1], tracked ? 0xFFFFFFFFu : 0u, __ATOMIC_RELEASE);
}

bool Runtime::GqrFastMatches(const State& s) const noexcept {
    if (!backend_) return true;
    const uint32_t seq1 = gqrSeq_.load(std::memory_order_acquire);
    if (seq1 & 1u) return false;
    if (gqrKnown_.load(std::memory_order_relaxed) != 0xFFu) return false;
    uint8_t active = static_cast<uint8_t>(~gqrDynamic_.load(std::memory_order_relaxed));
    while (active) {
        const uint32_t n = static_cast<uint32_t>(__builtin_ctz(active));
        active &= static_cast<uint8_t>(active - 1u);
        if (s.gqr[n] != gqrValue_[n].load(std::memory_order_relaxed)) return false;
    }
    return gqrSeq_.load(std::memory_order_acquire) == seq1;
}

void Runtime::GqrChangedLocked(uint32_t n, uint32_t value, bool otherRunning) noexcept {
    const uint8_t bit = static_cast<uint8_t>(1u << n);
    if (gqr_.dynamic & bit) return;
    if (!(gqr_.known & bit)) {
        gqr_.known |= bit;
        gqr_.value[n] = value;
        // Defensive: whenever running_ > 0, the running activation already synced all 8 GQRs before EnterCodeLocked.
        if (otherRunning) gqr_.dynamic |= bit;
        GqrPublishLocked(n);
        return;
    }
    if (gqr_.value[n] == value) return;
    for (uint32_t id = 0; id < regions_.size(); ++id) {
        const Region* r = regions_[id].get();
        if (r && r->live && r->codeOffset != kNoCode && (r->gqrMask & bit)) {
            KillLocked(id);
            ++gqr_.invalidations;
        }
    }
    ++gqr_.changes[n];
    if (gqr_.changes[n] >= kGqrThrashLimit || otherRunning)
        gqr_.dynamic |= bit;
    else
        gqr_.value[n] = value;
    GqrPublishLocked(n);
}

void Runtime::GqrSyncLocked(const State& s) noexcept {
    if (!backend_) return;
    // Fast path once all 8 GQRs have been observed: check only the specialized bits (in most runs, none disagree).
    if (gqr_.known == 0xFFu) {
        uint8_t active = static_cast<uint8_t>(~gqr_.dynamic);
        while (active) {
            const uint32_t n = static_cast<uint32_t>(__builtin_ctz(active));
            active &= static_cast<uint8_t>(active - 1u);
            if (s.gqr[n] != gqr_.value[n]) GqrChangedLocked(n, s.gqr[n], running_.load(std::memory_order_seq_cst) > 0);
        }
        return;
    }
    // Caller is outside compiled code (inCode == false), so `running_` counts only OTHER activations in compiled code.
    const bool otherRunning = running_.load(std::memory_order_seq_cst) > 0;
    for (uint32_t n = 0; n < 8; ++n) GqrChangedLocked(n, s.gqr[n], otherRunning);
}

void Runtime::GqrWrite(State& s, uint32_t n) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    // Caller is inside compiled code (inCode == true, counted in `running_`), so another activation is concurrently in
    // compiled code iff `running_ > 1`.
    GqrChangedLocked(n & 7u, s.gqr[n & 7u], running_.load(std::memory_order_seq_cst) > 1);
}

ir::GqrAssumption Runtime::GqrAssumptionLocked() const noexcept {
    ir::GqrAssumption a;
    if (!backend_) return a;
    a.usable = static_cast<uint8_t>(gqr_.known & ~gqr_.dynamic);
    for (uint32_t n = 0; n < 8; ++n) a.value[n] = gqr_.value[n];
    return a;
}

bool Runtime::GqrHoldsLocked(uint8_t mask, const uint32_t* values) const noexcept {
    if (mask & ~(gqr_.known & ~gqr_.dynamic)) return false;
    for (uint32_t n = 0; n < 8; ++n)
        if ((mask >> n) & 1u && values[n] != gqr_.value[n]) return false;
    return true;
}

void Runtime::GqrDependLocked(Region& r, uint8_t mask) noexcept {
    r.gqrMask = mask;
    if (mask) ++gqr_.specialized;
}

GqrStats Runtime::GqrStatsSnapshot() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    GqrStats s;
    s.known = gqr_.known;
    s.dynamic = gqr_.dynamic;
    for (uint32_t n = 0; n < 8; ++n) {
        s.value[n] = gqr_.value[n];
        s.changes[n] = gqr_.changes[n];
    }
    s.invalidations = gqr_.invalidations;
    s.specialized = gqr_.specialized;
    return s;
}

GqrStats GetGqrStats(const Engine& engine) noexcept {
    const Runtime& r = static_cast<const Runtime&>(engine);
    return r.GqrStatsSnapshot();
}

}  // namespace poyopc::rt

extern "C" void PoyoRtGqrWrite(poyopc::State* s, uint32_t n) noexcept {
    auto* e = reinterpret_cast<poyopc::rt::Entry*>(s->scratch[poyopc::abi::kSlotRuntime]);
    e->rt->GqrWrite(*s, n);
}
