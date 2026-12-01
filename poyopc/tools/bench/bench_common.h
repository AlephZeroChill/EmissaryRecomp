// SPDX-License-Identifier: GPL-2.0-or-later
//
// PoyoPC benchmark / oracle helpers shared by tools/bench (poyo_bench) and tools/oracle_diff: a tiny PowerPC
// assembler with labels, the oracle RegState <-> PoyoPC State conversion, and the oracle's per-case memory setup on a
// GuestMemory (mirrors oracle_dolphin.cpp PrepareMemory). Header-only; needs the PoyoPC include paths (src/, include/)
// and tools/dolphin_oracle (oracle_protocol.h).
#pragma once

#include "isa/cr.h"
#include "mem/guest_memory.h"
#include "oracle_protocol.h"
#include "poyopc/state.h"

#include <cstdint>
#include <cstring>
#include <vector>

namespace bench {

// ---- PowerPC encoders -----------------------------------------------------------------------------------------

namespace ppc {
constexpr uint32_t D(uint32_t op, uint32_t d, uint32_t a, int32_t imm) {
    return (op << 26) | (d << 21) | (a << 16) | (static_cast<uint32_t>(imm) & 0xFFFFu);
}
constexpr uint32_t X(uint32_t op, uint32_t d, uint32_t a, uint32_t b, uint32_t xo, uint32_t rc = 0) {
    return (op << 26) | (d << 21) | (a << 16) | (b << 11) | (xo << 1) | rc;
}
constexpr uint32_t A(uint32_t op, uint32_t d, uint32_t a, uint32_t b, uint32_t c, uint32_t xo) {
    return (op << 26) | (d << 21) | (a << 16) | (b << 11) | (c << 6) | (xo << 1);
}
constexpr uint32_t kBlr = 0x4E800020u;
constexpr uint32_t kCrClr6 = 0x4CC63182u;  // crxor 6,6,6: no FP arguments in registers (variadic calls)
constexpr uint32_t kCrSet6 = 0x4CC63242u;  // creqv 6,6,6: FP arguments in registers
}  // namespace ppc

class Asm {
public:
    explicit Asm(uint32_t org) : org_(org) {}
    uint32_t org() const { return org_; }
    uint32_t pc() const { return org_ + 4 * static_cast<uint32_t>(words_.size()); }
    const std::vector<uint32_t>& words() const { return words_; }
    void Word(uint32_t w) { words_.push_back(w); }

    int Label() {
        labels_.push_back(-1);
        return static_cast<int>(labels_.size()) - 1;
    }
    void Bind(int l) { labels_[l] = static_cast<int64_t>(words_.size()); }
    uint32_t Address(int l) const { return org_ + 4 * static_cast<uint32_t>(labels_[l]); }

    // integer
    void addi(uint32_t d, uint32_t a, int32_t i) { Word(ppc::D(14, d, a, i)); }
    void addis(uint32_t d, uint32_t a, int32_t i) { Word(ppc::D(15, d, a, i)); }
    void li(uint32_t d, int32_t i) { addi(d, 0, i); }
    void lis(uint32_t d, int32_t i) { addis(d, 0, i); }
    void ori(uint32_t a, uint32_t s, uint32_t i) { Word(ppc::D(24, s, a, static_cast<int32_t>(i))); }
    void xori(uint32_t a, uint32_t s, uint32_t i) { Word(ppc::D(26, s, a, static_cast<int32_t>(i))); }
    void mulli(uint32_t d, uint32_t a, int32_t i) { Word(ppc::D(7, d, a, i)); }
    void LoadImm(uint32_t d, uint32_t v) {
        lis(d, static_cast<int16_t>(v >> 16));
        ori(d, d, v & 0xFFFFu);
    }
    void add(uint32_t d, uint32_t a, uint32_t b) { Word(ppc::X(31, d, a, b, 266)); }
    void subf(uint32_t d, uint32_t a, uint32_t b) { Word(ppc::X(31, d, a, b, 40)); }
    void mullw(uint32_t d, uint32_t a, uint32_t b) { Word(ppc::X(31, d, a, b, 235)); }
    void divwu(uint32_t d, uint32_t a, uint32_t b) { Word(ppc::X(31, d, a, b, 459)); }
    void or_(uint32_t a, uint32_t s, uint32_t b) { Word(ppc::X(31, s, a, b, 444)); }
    void xor_(uint32_t a, uint32_t s, uint32_t b) { Word(ppc::X(31, s, a, b, 316)); }
    void and_(uint32_t a, uint32_t s, uint32_t b) { Word(ppc::X(31, s, a, b, 28)); }
    void slw(uint32_t a, uint32_t s, uint32_t b) { Word(ppc::X(31, s, a, b, 24)); }
    void srw(uint32_t a, uint32_t s, uint32_t b) { Word(ppc::X(31, s, a, b, 536)); }
    void mr(uint32_t a, uint32_t s) { or_(a, s, s); }
    void rlwinm(uint32_t a, uint32_t s, uint32_t sh, uint32_t mb, uint32_t me) {
        Word((21u << 26) | (s << 21) | (a << 16) | (sh << 11) | (mb << 6) | (me << 1));
    }
    void cmpwi(uint32_t crf, uint32_t a, int32_t i) { Word(ppc::D(11, crf << 2, a, i)); }
    void cmplwi(uint32_t crf, uint32_t a, uint32_t i) { Word(ppc::D(10, crf << 2, a, static_cast<int32_t>(i))); }
    void cmpw(uint32_t crf, uint32_t a, uint32_t b) { Word(ppc::X(31, crf << 2, a, b, 0)); }

    // memory
    void lwz(uint32_t d, int32_t o, uint32_t a) { Word(ppc::D(32, d, a, o)); }
    void lbz(uint32_t d, int32_t o, uint32_t a) { Word(ppc::D(34, d, a, o)); }
    void stw(uint32_t s, int32_t o, uint32_t a) { Word(ppc::D(36, s, a, o)); }
    void stwu(uint32_t s, int32_t o, uint32_t a) { Word(ppc::D(37, s, a, o)); }
    void lfs(uint32_t d, int32_t o, uint32_t a) { Word(ppc::D(48, d, a, o)); }
    void lfd(uint32_t d, int32_t o, uint32_t a) { Word(ppc::D(50, d, a, o)); }
    void stfs(uint32_t s, int32_t o, uint32_t a) { Word(ppc::D(52, s, a, o)); }
    void stfd(uint32_t s, int32_t o, uint32_t a) { Word(ppc::D(54, s, a, o)); }
    void lwzx(uint32_t d, uint32_t a, uint32_t b) { Word(ppc::X(31, d, a, b, 23)); }
    void stwx(uint32_t s, uint32_t a, uint32_t b) { Word(ppc::X(31, s, a, b, 151)); }
    void lfdx(uint32_t d, uint32_t a, uint32_t b) { Word(ppc::X(31, d, a, b, 599)); }
    void lfsx(uint32_t d, uint32_t a, uint32_t b) { Word(ppc::X(31, d, a, b, 535)); }
    void stfsx(uint32_t s, uint32_t a, uint32_t b) { Word(ppc::X(31, s, a, b, 663)); }
    void stfdx(uint32_t s, uint32_t a, uint32_t b) { Word(ppc::X(31, s, a, b, 727)); }
    void psq_l(uint32_t d, int32_t o, uint32_t a, uint32_t w, uint32_t q) {
        Word((56u << 26) | (d << 21) | (a << 16) | (w << 15) | (q << 12) | (static_cast<uint32_t>(o) & 0xFFFu));
    }
    void psq_st(uint32_t s, int32_t o, uint32_t a, uint32_t w, uint32_t q) {
        Word((60u << 26) | (s << 21) | (a << 16) | (w << 15) | (q << 12) | (static_cast<uint32_t>(o) & 0xFFFu));
    }

    // floating point (double: opcode 63, single: 59, paired: 4)
    void fadd(uint32_t d, uint32_t a, uint32_t b) { Word(ppc::A(63, d, a, b, 0, 21)); }
    void fsub(uint32_t d, uint32_t a, uint32_t b) { Word(ppc::A(63, d, a, b, 0, 20)); }
    void fmul(uint32_t d, uint32_t a, uint32_t c) { Word(ppc::A(63, d, a, 0, c, 25)); }
    void fmadd(uint32_t d, uint32_t a, uint32_t c, uint32_t b) { Word(ppc::A(63, d, a, b, c, 29)); }
    void fnmsub(uint32_t d, uint32_t a, uint32_t c, uint32_t b) { Word(ppc::A(63, d, a, b, c, 30)); }
    void fadds(uint32_t d, uint32_t a, uint32_t b) { Word(ppc::A(59, d, a, b, 0, 21)); }
    void fmuls(uint32_t d, uint32_t a, uint32_t c) { Word(ppc::A(59, d, a, 0, c, 25)); }
    void fmadds(uint32_t d, uint32_t a, uint32_t c, uint32_t b) { Word(ppc::A(59, d, a, b, c, 29)); }
    void fmr(uint32_t d, uint32_t b) { Word(ppc::X(63, d, 0, b, 72)); }
    void frsp(uint32_t d, uint32_t b) { Word(ppc::X(63, d, 0, b, 12)); }
    void ps_add(uint32_t d, uint32_t a, uint32_t b) { Word(ppc::A(4, d, a, b, 0, 21)); }
    void ps_mul(uint32_t d, uint32_t a, uint32_t c) { Word(ppc::A(4, d, a, 0, c, 25)); }
    void ps_madd(uint32_t d, uint32_t a, uint32_t c, uint32_t b) { Word(ppc::A(4, d, a, b, c, 29)); }
    void ps_merge10(uint32_t d, uint32_t a, uint32_t b) { Word(ppc::X(4, d, a, b, 592)); }

    // SPRs / branches
    void mflr(uint32_t d) { Word(0x7C0802A6u | (d << 21)); }
    void mtlr(uint32_t s) { Word(0x7C0803A6u | (s << 21)); }
    void mtctr(uint32_t s) { Word(0x7C0903A6u | (s << 21)); }
    void blr() { Word(ppc::kBlr); }
    void blTo(uint32_t target) { Word((18u << 26) | ((target - pc()) & 0x03FFFFFCu) | 1u); }
    void b(int l) { Fix(l, false, (18u << 26)); }
    void bl(int l) { Fix(l, false, (18u << 26) | 1u); }
    void bc(uint32_t bo, uint32_t bi, int l) { Fix(l, true, (16u << 26) | (bo << 21) | (bi << 16)); }
    void bne(int l, uint32_t crf = 0) { bc(4, crf * 4 + 2, l); }
    void beq(int l, uint32_t crf = 0) { bc(12, crf * 4 + 2, l); }
    void blt(int l, uint32_t crf = 0) { bc(12, crf * 4 + 0, l); }
    void bge(int l, uint32_t crf = 0) { bc(4, crf * 4 + 0, l); }
    void bdnz(int l) { bc(16, 0, l); }

    // Resolves label references. False on an unbound label or an out-of-range displacement.
    bool Finish() {
        for (const Fixup& f : fixups_) {
            if (labels_[f.label] < 0) return false;
            const int32_t disp = static_cast<int32_t>(Address(f.label) - (org_ + 4 * static_cast<uint32_t>(f.index)));
            if (f.conditional && (disp < -32768 || disp > 32767)) return false;
            words_[f.index] |= f.conditional ? (static_cast<uint32_t>(disp) & 0xFFFCu)
                                             : (static_cast<uint32_t>(disp) & 0x03FFFFFCu);
        }
        fixups_.clear();
        return true;
    }

private:
    struct Fixup {
        size_t index;
        int label;
        bool conditional;
    };
    void Fix(int l, bool cond, uint32_t w) {
        fixups_.push_back({words_.size(), l, cond});
        Word(w);
    }
    uint32_t org_;
    std::vector<uint32_t> words_;
    std::vector<int64_t> labels_;
    std::vector<Fixup> fixups_;
};

// ---- State conversion (as tools/oracle_diff and oracle_dolphin.cpp) -------------------------------------------

inline void LoadRegState(poyopc::State& s, const oracle::RegState& in, uint32_t pc) {
    std::memset(&s, 0, sizeof(s));
    for (int i = 0; i < 32; ++i) s.gpr[i] = in.gpr[i];
    poyopc::isa::CrvUnpack(in.cr, s.cr);
    s.lr = in.lr;
    s.ctr = in.ctr;
    poyopc::SetXer(s, in.xer);
    s.fpscr = in.fpscr;
    s.msr = in.msr;
    for (int i = 0; i < 8; ++i) s.gqr[i] = in.gqr[i];
    for (int i = 0; i < 32; ++i) {
        s.fpr[i].ps0 = in.fpr[i][0];
        s.fpr[i].ps1 = in.fpr[i][1];
    }
    // Wii BS2 values (oracle_dolphin.cpp SetupWiiBs2).
    s.spr[poyopc::spr::kHid0] = 0x0011c664;
    s.spr[poyopc::spr::kHid2] = 0xe0000000;
    s.spr[poyopc::spr::kHid4] = 0x83900000;
    s.spr[poyopc::spr::kPvr] = 0x00087102;
    s.pc = pc;
}

inline void SaveRegState(const poyopc::State& s, oracle::RegState& o) {
    o = oracle::RegState{};
    for (int i = 0; i < 32; ++i) o.gpr[i] = s.gpr[i];
    o.cr = poyopc::isa::CrvPack(s.cr);
    o.lr = s.lr;
    o.ctr = s.ctr;
    o.xer = poyopc::GetXer(s);
    o.fpscr = s.fpscr;
    o.msr = s.msr;
    for (int i = 0; i < 8; ++i) o.gqr[i] = s.gqr[i];
    o.pc = s.pc;
    o.srr0 = s.srr0;
    o.srr1 = s.srr1;
    for (int i = 0; i < 32; ++i) {
        o.fpr[i][0] = s.fpr[i].ps0;
        o.fpr[i][1] = s.fpr[i].ps1;
    }
}

// ---- Case memory on a GuestMemory (oracle_dolphin.cpp PrepareMemory) -------------------------------------------

struct CaseMemory {
    std::vector<oracle::MemRange> dirty;  // ranges the previous case wrote / declared, zeroed before the next

    // Zeroes the previous case's ranges, the data windows and the code window, applies the MemInits and the code.
    // `stopWord` is written at the end pc when that word is zero (0: leave it zero). Returns every range written
    // (for InvalidateRange).
    std::vector<oracle::MemRange> Prepare(poyopc::GuestMemory& m, const oracle::Case& c, uint32_t stopWord) {
        std::vector<oracle::MemRange> written;
        const auto zero = [&](uint32_t a, uint32_t n) {
            if (n == 0) return;
            m.Fill(a, 0, n);
            written.push_back({a, n});
        };
        const uint32_t window = oracle::kMaxCodeWords * 4;
        for (const oracle::MemRange& r : dirty) zero(r.address, r.length);
        dirty.clear();
        zero(oracle::kDataBase, oracle::kDataSize);
        zero(oracle::kMem2DataBase, oracle::kDataSize);
        zero(c.start, window + 4);
        for (const oracle::MemInit& mi : c.memInit) {
            const uint32_t n = static_cast<uint32_t>(mi.bytes.size());
            m.Write(mi.address, mi.bytes.data(), n);
            written.push_back({mi.address, n});
            dirty.push_back({mi.address, n});
        }
        WriteCode(m, c);
        const uint32_t end = c.EndPc();
        uint32_t w = 0;
        m.Read(end, &w, 4);
        if (w == 0 && stopWord != 0) Put32(m, end, stopWord);
        for (const oracle::MemRange& r : c.memRead) dirty.push_back(r);
        dirty.push_back({c.start, window + 4});
        dirty.push_back({end, 4});
        written.push_back({end, 4});
        return written;
    }

    // Re-applies only the MemInits (a warm re-run of the same case: code bytes are unchanged, nothing to invalidate).
    static void Reapply(poyopc::GuestMemory& m, const oracle::Case& c) {
        for (const oracle::MemInit& mi : c.memInit)
            m.Write(mi.address, mi.bytes.data(), static_cast<uint32_t>(mi.bytes.size()));
    }

    static void WriteCode(poyopc::GuestMemory& m, const oracle::Case& c) {
        for (size_t i = 0; i < c.code.size(); ++i) Put32(m, c.start + 4 * static_cast<uint32_t>(i), c.code[i]);
    }
    static void Put32(poyopc::GuestMemory& m, uint32_t a, uint32_t v) {
        const uint32_t be = __builtin_bswap32(v);
        m.Write(a, &be, 4);
    }
    static void ReadRanges(const poyopc::GuestMemory& m, const oracle::Case& c, oracle::Result& r) {
        r.mem.clear();
        for (const oracle::MemRange& mr : c.memRead) {
            oracle::MemDump d;
            d.address = mr.address;
            d.bytes.resize(mr.length);
            m.Read(mr.address, d.bytes.data(), mr.length);
            r.mem.push_back(std::move(d));
        }
    }
};

}  // namespace bench
