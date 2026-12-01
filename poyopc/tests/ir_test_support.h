// Shared helpers for the IR tests: a deterministic RNG, random guest states, state comparison, a random well-formed
// Function generator (through the Builder) and drivers that run functions with fake Interp / callee semantics.
#pragma once

#include "ir/builder.h"
#include "ir/ir.h"
#include "ir/ir_interp.h"
#include "mem/test_window.h"
#include "poyopc/state.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace poyo_test_ir {

struct Rng {
    uint64_t s;
    explicit Rng(uint64_t seed) : s(seed ? seed : 1) {}
    uint64_t Next() {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return s;
    }
    uint32_t Below(uint32_t n) { return static_cast<uint32_t>(Next() % n); }
    bool Chance(uint32_t percent) { return Below(100) < percent; }
};

// Guest memory the generated functions use: [kMemBase, kMemBase + kMemSize).
inline constexpr uint32_t kMemBase = 0x80010000u;
inline constexpr uint32_t kMemSize = 0x1000u;

void RandomState(poyopc::State& s, Rng& rng);
void RandomMemory(poyopc::TestWindow& w, Rng& rng);
// Compares the architectural parts of two states (not scratch); describes the first difference.
bool SameState(const poyopc::State& a, const poyopc::State& b, std::string* diff);
bool SameMemory(poyopc::TestWindow& a, poyopc::TestWindow& b, std::string* diff);

// A fake Op::Interp: a deterministic function of State and the word (changes r5, r6, cr1, ctr... so barrier flushing
// and reloading matter).
poyopc::ir::ExitReason FakeInterp(poyopc::State& s, const poyopc::Bus& bus, uint32_t pc, uint32_t word) noexcept;
// A fake callee for Call / CallIndirect: a deterministic function of State and the target.
void FakeCallee(poyopc::State& s, uint32_t target);

// Runs f from its entry; Interp uses FakeInterp, calls run FakeCallee and resume at the continuation.
poyopc::ir::IrResult RunFake(const poyopc::ir::Function& f, poyopc::State& s, const poyopc::Bus& bus,
                             const poyopc::ir::IrInterpOptions* base = nullptr);

struct GenOptions {
    uint32_t maxDepth = 3;
    uint32_t maxOpsPerBlock = 10;
    bool calls = true;
    bool barriers = true;
    bool fp = true;
    bool memory = true;
    bool storeBursts = true;  // runs of stores around one base (what ir::CoalesceStores groups)
};
poyopc::ir::Function RandomFunction(Rng& rng, const GenOptions& opt = {});

// Functions whose stores ir::CoalesceStores groups (already grouped, minMembers 2, verified): `shape` <
// kGroupedStoreShapes. Bases come from r3 (r4 for a second base) as given, so a test chooses aligned, unaligned,
// page-crossing, mirrored or wrapping addresses; values from r5..r8, cr1 and constants. Shapes: a word run, a stwu
// prologue chain, mixed sizes / unaligned offsets / reversed / constant values with a load in between, 64 words
// (4 dirty bytes), two interleaved bases, constant addresses across a page, 512 bytes (8 dirty bytes), 300 bytes
// (5 dirty bytes).
inline constexpr int kGroupedStoreShapes = 8;
poyopc::ir::Function GroupedStoreFunction(int shape);

// One random-state differential run: original vs transformed, `runs` states. Returns false with a description.
bool SameBehaviour(const poyopc::ir::Function& a, const poyopc::ir::Function& b, uint64_t seed, int runs,
                   std::string* diff, const poyopc::ir::IrInterpOptions* optionsB = nullptr);

}  // namespace poyo_test_ir
