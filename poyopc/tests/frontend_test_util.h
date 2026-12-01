// Frontend test support: a tiny PPC assembler, program setup, and the differential runner that executes a program in
// the reference interpreter and in compiled regions (BuildRegion -> Verify -> passes -> Verify -> the IR interpreter,
// plain and in allocated mode for an x86-64-like and an AArch64-like register file) and compares State and memory.
#pragma once

#include "frontend/frontend.h"
#include "ir/ir.h"
#include "ir/regalloc.h"
#include "isa/decode.h"
#include "mem/guest_memory.h"
#include "poyopc/state.h"

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace fe_test {

struct Rng {
    uint64_t s;
    explicit Rng(uint64_t seed) : s(seed ? seed : 1) {}
    uint64_t Next() {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return s;
    }
    uint32_t U32() { return static_cast<uint32_t>(Next() >> 16); }
    uint32_t Below(uint32_t n) { return n ? static_cast<uint32_t>(Next() % n) : 0; }
    bool Chance(uint32_t pct) { return Below(100) < pct; }
};

// Env var as a count (or the default).
uint64_t EnvCount(const char* name, uint64_t fallback);

// Register files as the backends will describe them (spill area: jit_abi.h kSpillBytes).
inline constexpr uint32_t kSpillBytes = 1136;
void SetTiedIntOps(poyopc::ir::TargetRegs& t);
poyopc::ir::TargetRegs X64Regs();
poyopc::ir::TargetRegs A64Regs();

// --- encoders (fields OR-ed into isa::Encode)
namespace enc {
using poyopc::isa::Opcode;
uint32_t D(Opcode op, uint32_t rd, uint32_t ra, int32_t simm);      // D-form (addi, lwz, stw, cmpi via Cmpi())
uint32_t X(Opcode op, uint32_t rd, uint32_t ra, uint32_t rb, bool rc = false, bool oe = false);
uint32_t Cmpi(uint32_t crf, uint32_t ra, int32_t simm);
uint32_t Cmpli(uint32_t crf, uint32_t ra, uint32_t uimm);
uint32_t Cmp(uint32_t crf, uint32_t ra, uint32_t rb, bool logical = false);
uint32_t Rlwinm(uint32_t ra, uint32_t rs, uint32_t sh, uint32_t mb, uint32_t me, bool rc = false);
uint32_t B(int32_t disp, bool lk = false, bool aa = false);
uint32_t Bc(uint32_t bo, uint32_t bi, int32_t disp, bool lk = false);
uint32_t Bclr(uint32_t bo, uint32_t bi, bool lk = false);
uint32_t Bcctr(uint32_t bo, uint32_t bi, bool lk = false);
uint32_t Mtspr(uint32_t spr, uint32_t rs);
uint32_t Mfspr(uint32_t rd, uint32_t spr);
uint32_t Mtcrf(uint32_t crm, uint32_t rs);
uint32_t Mfcr(uint32_t rd);
uint32_t CrOp(Opcode op, uint32_t bd, uint32_t ba, uint32_t bb);
uint32_t Li(uint32_t rd, int32_t v);
uint32_t Lis(uint32_t rd, uint32_t hi);
uint32_t Ori(uint32_t ra, uint32_t rs, uint32_t uimm);
inline constexpr uint32_t kBlr = 0x4E800020u;
inline constexpr uint32_t kBctr = 0x4E800420u;
inline constexpr uint32_t kBctrl = 0x4E800421u;
inline constexpr uint32_t kNop = 0x60000000u;
}  // namespace enc

struct MemBlock {
    uint32_t address;
    std::vector<uint8_t> bytes;
};

// A program: words placed anywhere, memory images, an initial state, an entry and an end pc (the end pc's word is
// forced to 0, an invalid word, so compiled code leaves exactly where the reference interpreter stops).
struct Program {
    std::string name;
    uint32_t entry = 0x80003000u;
    uint32_t end = 0;
    std::vector<std::pair<uint32_t, uint32_t>> words;  // (address, word)
    std::vector<MemBlock> mem;
    poyopc::State init{};
    uint64_t maxInstructions = 200000;
    poyopc::frontend::RegionOptions options{};
    std::vector<std::pair<uint32_t, uint32_t>> compare;  // extra (address, size) ranges compared after the run
    bool dataWindows = true;  // zero / compare kData1 and kData2 (off for programs running over a loaded image)
};

// The data windows every program may use (zeroed before each run, compared after it).
inline constexpr uint32_t kData1 = 0x80100000u, kData2 = 0x90100000u, kDataSize = 0x10000u;

struct DiffStats {
    uint64_t programs = 0, compared = 0, skipped = 0;
    uint64_t regions = 0, refInstructions = 0, interpFallbacks = 0;
    uint64_t allocFailures = 0;   // regions run plain in the allocated modes because Allocate failed
    uint64_t selfModifying = 0;   // skipped: stores into protected code
};

class Differ {
public:
    Differ();
    // Runs `p` in the reference interpreter, then in compiled regions in every mode. Returns false (and a
    // description) on any difference or pipeline failure. Programs the reference does not finish within
    // maxInstructions are skipped (counted in stats().skipped).
    bool Run(const Program& p, std::string* diff);
    const DiffStats& stats() const { return stats_; }
    // Writes bytes into both memories once (a loaded executable the programs run over).
    // Every run then starts from exactly that image: blocks stores dirtied are restored (GuestMemory's dirty map).
    void LoadImage(uint32_t address, const uint8_t* bytes, uint32_t size);
    // Stores into [address, address + size) during compiled runs make the program "self-modifying": it is skipped
    // (the tests do not model invalidation; the runtime does).
    void ProtectCode(uint32_t address, uint32_t size);
    // Makes the guard after the guest window readable in both memories (POSIX only; returns false elsewhere), so a
    // multi-byte access to the window's last bytes reads zeros instead of faulting. Real code run on synthetic inputs
    // computes such addresses.
    bool ReadableWindowEnd();
    bool allocatedModes = true;

private:
    struct Compiled {
        poyopc::ir::Function f;
        poyopc::ir::Allocation alloc[2];
        bool allocated[2] = {false, false};
    };
    void Setup(poyopc::GuestMemory& m, const Program& p);
    void RestoreImage(poyopc::GuestMemory& m);
    // After a failure: runs the program region by region (plain mode), advancing the reference interpreter to each
    // region's exit pc and comparing State there; describes the first region whose exit state differs.
    std::string Lockstep(const Program& p);
    static void SlowStore(void* user, uint32_t address, const uint8_t* bytes, uint32_t size) noexcept;
    bool codeWritten_ = false;
    std::vector<uint8_t> pristine_;  // MEM1 as loaded (image mode); MEM2 is restored to zero
    const Compiled* Compile(const Program& p, uint32_t pc, std::string* err);
    bool RunEngine(const Program& p, poyopc::State& s, int mode, poyopc::ir::ExitReason& reason, std::string* err);

    std::unique_ptr<poyopc::GuestMemory> ref_, eng_;
    poyopc::Bus refBus_{}, engBus_{};
    poyopc::ir::TargetRegs targets_[2];
    std::unordered_map<uint32_t, std::unique_ptr<Compiled>> cache_;
    std::vector<std::pair<uint32_t, uint32_t>> lastRanges_;
    DiffStats stats_;
};

// Compares the architectural state (everything but scratch); describes the first difference.
bool SameState(const poyopc::State& a, const poyopc::State& b, std::string* diff);

// A random initial state (GPRs, CR, FPRs, XER...) with LR / CTR left to the caller.
void RandomState(poyopc::State& s, Rng& rng);

}  // namespace fe_test
