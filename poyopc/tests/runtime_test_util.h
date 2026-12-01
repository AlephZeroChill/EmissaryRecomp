// Helpers for the runtime tests: a tiny PowerPC assembler with labels (on the interpreter tests' encoders), a test
// machine (an Engine plus a reference memory for interp::Run), state / memory comparison, and a driver that runs a
// test body in both engine modes (native backend when the host has one, and the IR interpreter).
#pragma once

#include "harness.h"
#include "interp_test_util.h"

#include "interp/interp.h"
#include "mem/guest_memory.h"
#include "poyopc/engine.h"
#include "poyopc/state.h"
#include "runtime/introspect.h"
#include "runtime/jit_abi.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace rt_test {

using poyopc::isa::Opcode;

// Registers by number, for readability.
enum : uint32_t { r0 = 0, r1, r2, r3, r4, r5, r6, r7, r8, r9, r10, r11, r12, r13, r14, r15, r16, r17, r18, r19, r20,
                  r21, r22, r23, r24, r25, r26, r27, r28, r29, r30, r31 };

class Asm {
public:
    explicit Asm(uint32_t org) : org_(org) {}

    uint32_t org() const { return org_; }
    uint32_t pc() const { return org_ + 4 * static_cast<uint32_t>(words_.size()); }
    const std::vector<uint32_t>& words() const { return words_; }

    int Label();
    void Bind(int label);
    uint32_t Address(int label) const;  // after Finish (or once bound)
    void Word(uint32_t w) { words_.push_back(w); }

    // integer
    void li(uint32_t d, int32_t imm) { Word(interp_test::DForm(Opcode::Addi, d, 0, imm)); }
    void lis(uint32_t d, int32_t imm) { Word(interp_test::DForm(Opcode::Addis, d, 0, imm)); }
    void LoadImm(uint32_t d, uint32_t value);  // lis + ori
    void addi(uint32_t d, uint32_t a, int32_t imm) { Word(interp_test::DForm(Opcode::Addi, d, a, imm)); }
    void ori(uint32_t a, uint32_t s, uint32_t imm) { Word(interp_test::DForm(Opcode::Ori, s, a, static_cast<int32_t>(imm))); }
    void add(uint32_t d, uint32_t a, uint32_t b) { Word(interp_test::XForm(Opcode::Add, d, a, b)); }
    void subf(uint32_t d, uint32_t a, uint32_t b) { Word(interp_test::XForm(Opcode::Subf, d, a, b)); }
    void mullw(uint32_t d, uint32_t a, uint32_t b) { Word(interp_test::XForm(Opcode::Mullw, d, a, b)); }
    void mr(uint32_t a, uint32_t s) { Word(interp_test::XForm(Opcode::Or, s, a, s)); }
    void slwi(uint32_t a, uint32_t s, uint32_t n) { Word(interp_test::MForm(Opcode::Rlwinm, a, s, n, 0, 31 - n)); }
    void rlwinm(uint32_t a, uint32_t s, uint32_t sh, uint32_t mb, uint32_t me) {
        Word(interp_test::MForm(Opcode::Rlwinm, a, s, sh, mb, me));
    }
    void cmpwi(uint32_t crf, uint32_t a, int32_t imm) {
        Word(interp_test::Cmp(Opcode::Cmpi, crf, a, static_cast<uint32_t>(imm)));
    }
    void cmplwi(uint32_t crf, uint32_t a, uint32_t imm) { Word(interp_test::Cmp(Opcode::Cmpli, crf, a, imm)); }
    void cmpw(uint32_t crf, uint32_t a, uint32_t b) { Word(interp_test::Cmp(Opcode::Cmp, crf, a, b)); }

    // memory
    void lwz(uint32_t d, int32_t disp, uint32_t a) { Word(interp_test::DForm(Opcode::Lwz, d, a, disp)); }
    void stw(uint32_t s, int32_t disp, uint32_t a) { Word(interp_test::DForm(Opcode::Stw, s, a, disp)); }
    void stwu(uint32_t s, int32_t disp, uint32_t a) { Word(interp_test::DForm(Opcode::Stwu, s, a, disp)); }
    void lwzx(uint32_t d, uint32_t a, uint32_t b) { Word(interp_test::XForm(Opcode::Lwzx, d, a, b)); }
    void stwx(uint32_t s, uint32_t a, uint32_t b) { Word(interp_test::XForm(Opcode::Stwx, s, a, b)); }
    void icbi(uint32_t a, uint32_t b) { Word(interp_test::XForm(Opcode::Icbi, 0, a, b)); }

    // SPRs
    void mflr(uint32_t d) { Word(interp_test::SprOp(Opcode::Mfspr, d, 8)); }
    void mtlr(uint32_t s) { Word(interp_test::SprOp(Opcode::Mtspr, s, 8)); }
    void mtctr(uint32_t s) { Word(interp_test::SprOp(Opcode::Mtspr, s, 9)); }

    // branches (to labels or absolute guest addresses)
    void b(int label) { Branch(label, false); }
    void bl(int label) { Branch(label, true); }
    void bTo(uint32_t target) { Word(interp_test::B(static_cast<int32_t>(target - pc()))); }
    void blTo(uint32_t target) { Word(interp_test::B(static_cast<int32_t>(target - pc()), true)); }
    void beq(int label, uint32_t crf = 0) { Cond(label, 12, crf * 4 + 2); }
    void bne(int label, uint32_t crf = 0) { Cond(label, 4, crf * 4 + 2); }
    void blt(int label, uint32_t crf = 0) { Cond(label, 12, crf * 4 + 0); }
    void bge(int label, uint32_t crf = 0) { Cond(label, 4, crf * 4 + 0); }
    void bgt(int label, uint32_t crf = 0) { Cond(label, 12, crf * 4 + 1); }
    void ble(int label, uint32_t crf = 0) { Cond(label, 4, crf * 4 + 1); }
    void bdnz(int label) { Cond(label, 16, 0); }
    void blr() { Word(interp_test::kBlr); }
    void bctr() { Word(interp_test::BcReg(Opcode::Bcctr, 20, 0)); }
    void bctrl() { Word(interp_test::BcReg(Opcode::Bcctr, 20, 0, true)); }

    // system
    void sc() { Word(0x44000002u); }
    void trap() { Word(interp_test::XForm(Opcode::Tw, 31, 0, 0)); }

    // Resolves label references (fatal on an unbound label).
    void Finish();

private:
    struct Fixup {
        size_t index;
        int label;
        bool conditional;
    };
    void Branch(int label, bool link);
    void Cond(int label, uint32_t bo, uint32_t bi);

    uint32_t org_;
    std::vector<uint32_t> words_;
    std::vector<int64_t> labels_;  // word index or -1
    std::vector<Fixup> fixups_;
};

enum class Mode { Native, Ir };
const char* ModeName(Mode m);

inline constexpr uint32_t kStackTop = 0x80F00000u;
inline constexpr uint32_t kSentinel = poyopc::abi::kSentinelPc;  // the LR Engine::Call gives a function

// An Engine and a reference memory with the same contents, for comparisons against interp::Run.
struct Machine {
    std::unique_ptr<poyopc::Engine> engine;
    std::unique_ptr<poyopc::GuestMemory> ref;
    poyopc::Bus refBus;
    Mode mode = Mode::Ir;
    bool native = false;  // the engine really compiles (Mode::Native and a backend exists)

    static std::unique_ptr<Machine> Create(Mode mode, poyopc::EngineOptions options = {});
    poyopc::GuestMemory& mem() { return engine->memory(); }

    // Host writes into both memories (engine: Write + InvalidateRange).
    void Load(const Asm& a);
    void Write32(uint32_t address, uint32_t value);
    uint32_t Read32(uint32_t address);
    uint32_t RefRead32(uint32_t address);

    poyopc::rt::EngineStats stats() const { return poyopc::rt::GetEngineStats(*engine); }

    // Reference: like Engine::Call (LR = sentinel) on the reference memory. Returns the exit reason.
    poyopc::ir::ExitReason RefCall(poyopc::State& s, uint32_t pc, uint64_t maxInstructions = 100000000);
    poyopc::ir::ExitReason RefRun(poyopc::State& s, uint32_t pc, uint64_t maxInstructions = 100000000);
};

// A state with the stack pointer set and everything else zero (FPSCR 0).
poyopc::State NewState();
// Architectural state comparison (not scratch, not pc unless asked). Describes the first difference.
bool SameState(const poyopc::State& a, const poyopc::State& b, std::string* diff, bool comparePc = false);
// Engine memory vs reference memory over [address, address + size).
bool SameMemory(Machine& m, uint32_t address, uint32_t size, std::string* diff);

// Runs body(mode) for both modes; failures name the mode.
template <typename F>
void ForBothModes(F&& body) {
    for (Mode mode : {Mode::Native, Mode::Ir}) {
        const bool before = poyo_test::CurrentFailed();
        body(mode);
        if (!before && poyo_test::CurrentFailed()) std::fprintf(stderr, "  (in mode %s)\n", ModeName(mode));
    }
}

}  // namespace rt_test
