// Shared harness for the x86-64 backend tests: real guest memory (one for native code, one for the IR interpreter
// reference), an executable arena with the backend's stubs, test runtime symbols, and a differential runner that
// compiles an IR Function, runs it natively through the trampoline and compares State, guest memory and the dirty
// map with the IR interpreter (src/ir/ir_interp.h) on the same inputs.
//
// Native calls: the test lookup returns a registered region's offset for its pc, else the "fake stub": entered by a
// guest call it runs poyo_test_ir::FakeCallee and returns (`ret 8`) like the IR tests' fake callee; entered by a jump
// (an exit: the top frame is the trampoline's sentinel frame) it stores the pc and stops (kStatusStop).
#pragma once

#include "backend/backend.h"
#include "backend/x64/x64_backend.h"
#include "ir/ir.h"
#include "ir/ir_interp.h"
#include "ir/regalloc.h"
#include "mem/exec_memory.h"
#include "mem/guest_memory.h"
#include "poyopc/state.h"

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace poyo_x64 {

using poyopc::State;

// The guest range tests touch and compare (memory + dirty map): kMemBase - 0x1000 .. kMemBase + 0x2000.
inline constexpr uint32_t kCmpBase = 0x8000F000u;
inline constexpr uint32_t kCmpSize = 0x3000u;

struct RunResult {
    uint32_t status = 0;      // trampoline status (native) / the equivalent for the reference
    uint32_t pc = 0;          // State::pc after
    uint32_t reason = 0;      // HostExit reason
};

class Harness {
public:
    // options.interpThunk defaults to FakeInterpThunk (the IR tests' FakeInterp, as RunFake uses).
    explicit Harness(const poyopc::backend::X64Options& options = {});
    ~Harness();
    bool ok() const { return ok_; }
    const std::string& error() const { return error_; }

    poyopc::backend::Backend& backend() { return *backend_; }
    const poyopc::ir::TargetRegs& target() const { return backend_->Target(); }
    poyopc::GuestMemory& nat() { return *nat_; }
    poyopc::GuestMemory& ref() { return *ref_; }
    poyopc::Bus& natBus() { return natBus_; }
    poyopc::Bus& refBus() { return refBus_; }
    poyopc::ExecMemory& exec() { return *exec_; }
    const poyopc::backend::StubOffsets& stubs() const { return stubs_; }
    uint8_t& validity() { return *exec_->Data(validity_); }

    // Allocates (with `t`, a subset of the backend's registers or the backend's own) and compiles. On failure returns
    // false with a message.
    bool Compile(const poyopc::ir::Function& f, const poyopc::ir::TargetRegs& t, uint32_t* offset,
                 std::string* error, poyopc::ir::Allocation* allocOut = nullptr);
    void Register(uint32_t pc, uint32_t offset) { regions_[pc & 0x3FFFFFFCu] = offset; }
    void ClearRegions() { regions_.clear(); }
    // Drops compiled regions (keeps the stubs and the fake stub) when the arena is more than half full.
    void MaybeReset();

    // Native run from code offset `entry` (State::scratch bus / stack limit set here unless already set by the test).
    RunResult Enter(State& s, uint32_t entry);

    // Same random memory in both (words over the compared range), dirty maps cleared.
    void RandomizeMemory(uint64_t seed);
    // Compares memory bytes and dirty bytes of the compared range.
    bool SameMemory(std::string* diff);

    // Compiles f with `t`, runs it natively and through the IR interpreter (RunFake semantics: FakeInterp,
    // FakeCallee) on `init` under its FPSCR, and compares. memory: randomize from seed first when nonzero.
    bool Differential(const poyopc::ir::Function& f, const poyopc::ir::TargetRegs& t, const State& init,
                      std::string* diff, uint64_t memorySeed = 0);
    // The same with a function already compiled at `offset`.
    bool DifferentialCompiled(const poyopc::ir::Function& f, uint32_t offset, const State& init,
                              std::string* diff, uint64_t memorySeed = 0);

    // Slow-store calls seen by each side's Bus (the recording slowStore performs the store too).
    uint32_t natSlowStores = 0, refSlowStores = 0;
    // Hook behaviour for the hook stub: returns the status (0 = guest return). Default: 0.
    uint32_t (*hookFn)(State* s, uint32_t pc) noexcept = nullptr;
    uint32_t lookups = 0;
    std::unordered_map<uint32_t, uint32_t> lookupCount;  // canonical pc -> lookups
    // Unknown pcs: false = the fake stub (FakeCallee on a call, stop on a jump); true = the exit stub (kStatusStop,
    // State::pc = the pc), i.e. the compile stub's stop path.
    bool stopOnUnknown = false;
    // When set, consulted for unknown pcs first (before stopOnUnknown / the fake stub): a code offset, or
    // kNoOffset to fall through. The end-to-end tests compile regions on demand here.
    static constexpr uint32_t kNoOffset = 0xFFFFFFFFu;
    uint32_t (*compileHook)(Harness* h, State* s, uint32_t pc, void* user) noexcept = nullptr;
    void* compileUser = nullptr;
    std::vector<uint32_t> hookPcs;
    std::unordered_map<uint32_t, uint32_t> hooks;  // pc -> use the hook stub

    struct BusUser {
        Harness* h;
        poyopc::GuestMemory* m;
        bool native;
    };

private:
    friend uint32_t TestLookup(State* s, uint32_t pc) noexcept;
    friend uint32_t TestHook(State* s, uint32_t pc) noexcept;
    bool EmitFakeStub();

    bool ok_ = false;
    std::string error_;
    std::unique_ptr<poyopc::GuestMemory> nat_, ref_;
    poyopc::Bus natBus_{}, refBus_{};
    BusUser userNat_{}, userRef_{};
    std::unique_ptr<poyopc::ExecMemory> exec_;
    std::unique_ptr<poyopc::backend::Backend> backend_;
    poyopc::backend::StubOffsets stubs_{};
    uint32_t validity_ = 0;
    uint32_t fakeStub_ = 0;
    uint32_t keep_ = 0;
    std::unordered_map<uint32_t, uint32_t> regions_;
};

// TargetRegs variants for register pressure: the backend's registers limited to the first nInt / nVec (0 = every
// non-constant value spilled, constants rematerialized).
poyopc::ir::TargetRegs Limited(const poyopc::ir::TargetRegs& full, uint32_t nInt, uint32_t nVec);

// The CPU-feature configurations every test runs: all host features, none (baseline SSE2), and each optional feature
// alone off. Names for messages.
struct FeatureSet {
    const char* name;
    poyopc::CpuFeatures features;
};
std::vector<FeatureSet> FeatureSets(bool eachOff = false);

uint32_t FakeInterpThunk(State* s, uint32_t pc, uint32_t word) noexcept;

}  // namespace poyo_x64
