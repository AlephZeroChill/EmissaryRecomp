// Helpers for the reference interpreter tests: a CPU (State + TestWindow), instruction encoders built on
// isa::Encode, and assembling small programs into guest memory.
#pragma once

#include "harness.h"

#include "interp/interp.h"
#include "isa/cr.h"
#include "isa/decode.h"
#include "mem/test_window.h"
#include "poyopc/state.h"

#include <initializer_list>

namespace interp_test {

using poyopc::isa::Opcode;
using poyopc::ir::ExitReason;

inline constexpr uint32_t kPc = 0x80001000u;

struct Cpu {
    poyopc::TestWindow win;
    poyopc::State s{};

    poyopc::Bus& bus() { return win.bus(); }
    ExitReason Exec(uint32_t word, uint32_t pc = kPc) { return poyopc::interp::Execute(s, win.bus(), pc, word); }
    // Writes a program at `at` (big-endian words) and points the pc at it.
    void Load(uint32_t at, std::initializer_list<uint32_t> words) {
        uint32_t a = at;
        for (uint32_t w : words) {
            win.Poke32(a, w);
            a += 4;
        }
        s.pc = at;
    }
    uint32_t Read32(uint32_t a) { return poyopc::BusRead32(win.bus(), a); }
    uint8_t Read8(uint32_t a) { return poyopc::BusRead8(win.bus(), a); }
    void Write32(uint32_t a, uint32_t v) { win.Poke32(a, v); }
    uint32_t Cr(uint32_t field) const { return poyopc::isa::CrvNibble(s.cr[field]); }
    void SetCr(uint32_t field, uint32_t nibble) { s.cr[field] = poyopc::isa::CrvFromNibble(nibble); }
    uint32_t PackedCr() const { return poyopc::isa::CrvPack(s.cr); }
};

// Encoders (fields OR-ed into the canonical word).
constexpr uint32_t E(Opcode op) { return poyopc::isa::Encode(op); }
// D-form: rD/rS, rA, 16-bit immediate.
constexpr uint32_t DForm(Opcode op, uint32_t d, uint32_t a, int32_t imm) {
    return E(op) | (d << 21) | (a << 16) | (static_cast<uint32_t>(imm) & 0xFFFFu);
}
// X/XO-form: rD/rS, rA, rB, OE, Rc.
// OE only where the opcode has one (elsewhere bit 21 is part of the extended opcode).
constexpr uint32_t XForm(Opcode op, uint32_t d, uint32_t a, uint32_t b, bool rc = false, bool oe = false) {
    const bool hasOe = poyopc::isa::Has(op, poyopc::isa::kOpOe);
    return E(op) | (d << 21) | (a << 16) | (b << 11) | ((oe && hasOe) ? 0x400u : 0u) | (rc ? 1u : 0u);
}
// M-form: rlwinm / rlwimi / rlwnm.
constexpr uint32_t MForm(Opcode op, uint32_t a, uint32_t s, uint32_t shOrB, uint32_t mb, uint32_t me, bool rc = false) {
    return E(op) | (s << 21) | (a << 16) | (shOrB << 11) | (mb << 6) | (me << 1) | (rc ? 1u : 0u);
}
// Floating point: frD, frA, frB, frC. frC (bits 21..25) only for A-form opcodes: in X-form ones those bits are part
// of the extended opcode.
constexpr uint32_t AForm(Opcode op, uint32_t d, uint32_t a, uint32_t b, uint32_t c, bool rc = false) {
    const bool aForm = poyopc::isa::Info(op).xoKind == poyopc::isa::XoKind::X5;
    return E(op) | (d << 21) | (a << 16) | (b << 11) | (aForm ? (c << 6) : 0u) | (rc ? 1u : 0u);
}
constexpr uint32_t Cmp(Opcode op, uint32_t crf, uint32_t a, uint32_t bOrImm) {
    const bool imm = op == Opcode::Cmpi || op == Opcode::Cmpli;
    return E(op) | (crf << 23) | (a << 16) | (imm ? (bOrImm & 0xFFFFu) : (bOrImm << 11));
}
constexpr uint32_t Bc(uint32_t bo, uint32_t bi, int32_t disp, bool lk = false, bool aa = false) {
    return E(Opcode::Bc) | (bo << 21) | (bi << 16) | (static_cast<uint32_t>(disp) & 0xFFFCu) | (aa ? 2u : 0u) |
           (lk ? 1u : 0u);
}
constexpr uint32_t B(int32_t disp, bool lk = false, bool aa = false) {
    return E(Opcode::B) | (static_cast<uint32_t>(disp) & 0x03FFFFFCu) | (aa ? 2u : 0u) | (lk ? 1u : 0u);
}
constexpr uint32_t BcReg(Opcode op, uint32_t bo, uint32_t bi, bool lk = false) {
    return E(op) | (bo << 21) | (bi << 16) | (lk ? 1u : 0u);
}
constexpr uint32_t CrOp(Opcode op, uint32_t d, uint32_t a, uint32_t b) {
    return E(op) | (d << 21) | (a << 16) | (b << 11);
}
constexpr uint32_t SprOp(Opcode op, uint32_t r, uint32_t spr) { return E(op) | (r << 21) | poyopc::isa::SprField(spr); }

// Common words.
inline constexpr uint32_t kBlr = 0x4E800020u;
inline constexpr uint32_t kMflrR0 = 0x7C0802A6u;
inline constexpr uint32_t kMtlrR0 = 0x7C0803A6u;
inline constexpr uint32_t kMtctrR3 = 0x7C6903A6u;

}  // namespace interp_test
