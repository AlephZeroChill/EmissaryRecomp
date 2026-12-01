#include "backend/common/thunks.h"

#include "interp/interp.h"
#include "ir/helpers.h"
#include "isa/fpenv.h"
#include "mem/bus.h"
#include "runtime/jit_abi.h"

namespace poyopc::backend {
namespace {

const Bus& BusOf(const State* s) noexcept { return *reinterpret_cast<const Bus*>(s->scratch[abi::kSlotBus]); }

double TFAdd(double a, double b, double c) noexcept { (void)a; (void)b; (void)c; return isa::FAdd(a, b); }
double TFSub(double a, double b, double c) noexcept { (void)a; (void)b; (void)c; return isa::FSub(a, b); }
double TFMul(double a, double b, double c) noexcept { (void)a; (void)b; (void)c; return isa::FMul(a, b); }
double TFDiv(double a, double b, double c) noexcept { (void)a; (void)b; (void)c; return isa::FDiv(a, b); }
double TFAddS(double a, double b, double c) noexcept { (void)a; (void)b; (void)c; return isa::FAddS(a, b); }
double TFSubS(double a, double b, double c) noexcept { (void)a; (void)b; (void)c; return isa::FSubS(a, b); }
double TFMulS(double a, double b, double c) noexcept { (void)a; (void)b; (void)c; return isa::FMulS(a, b); }
double TFDivS(double a, double b, double c) noexcept { (void)a; (void)b; (void)c; return isa::FDivS(a, b); }
double TFMadd(double a, double b, double c) noexcept { (void)a; (void)b; (void)c; return isa::FMadd(a, b, c); }
double TFMsub(double a, double b, double c) noexcept { (void)a; (void)b; (void)c; return isa::FMsub(a, b, c); }
double TFNmadd(double a, double b, double c) noexcept { (void)a; (void)b; (void)c; return isa::FNmadd(a, b, c); }
double TFNmsub(double a, double b, double c) noexcept { (void)a; (void)b; (void)c; return isa::FNmsub(a, b, c); }
double TFMaddS(double a, double b, double c) noexcept { (void)a; (void)b; (void)c; return isa::FMaddS(a, b, c); }
double TFMsubS(double a, double b, double c) noexcept { (void)a; (void)b; (void)c; return isa::FMsubS(a, b, c); }
double TFNmaddS(double a, double b, double c) noexcept { (void)a; (void)b; (void)c; return isa::FNmaddS(a, b, c); }
double TFNmsubS(double a, double b, double c) noexcept { (void)a; (void)b; (void)c; return isa::FNmsubS(a, b, c); }
double TFNeg(double a, double b, double c) noexcept { (void)a; (void)b; (void)c; return isa::FNeg(a); }
double TFAbs(double a, double b, double c) noexcept { (void)a; (void)b; (void)c; return isa::FAbs(a); }
double TFNabs(double a, double b, double c) noexcept { (void)a; (void)b; (void)c; return isa::FNabs(a); }
double TFSel(double a, double b, double c) noexcept { (void)a; (void)b; (void)c; return isa::FSel(a, b, c); }
double TFRsp(double a, double b, double c) noexcept { (void)a; (void)b; (void)c; return isa::FRsp(a); }
double TFRes(double a, double b, double c) noexcept { (void)a; (void)b; (void)c; return isa::FRes(a); }
double TFRsqrte(double a, double b, double c) noexcept { (void)a; (void)b; (void)c; return isa::FRsqrte(a); }
double TFCtiw(double a, double b, double c) noexcept { (void)a; (void)b; (void)c; return isa::FCtiw(a); }
double TFCtiwz(double a, double b, double c) noexcept { (void)a; (void)b; (void)c; return isa::FCtiwz(a); }
void TPsAdd(isa::Pair* out, const isa::Pair* a, const isa::Pair* b, const isa::Pair* c) noexcept { (void)a; (void)b; (void)c; *out = isa::PsAdd(*a, *b); }
void TPsSub(isa::Pair* out, const isa::Pair* a, const isa::Pair* b, const isa::Pair* c) noexcept { (void)a; (void)b; (void)c; *out = isa::PsSub(*a, *b); }
void TPsMul(isa::Pair* out, const isa::Pair* a, const isa::Pair* b, const isa::Pair* c) noexcept { (void)a; (void)b; (void)c; *out = isa::PsMul(*a, *b); }
void TPsDiv(isa::Pair* out, const isa::Pair* a, const isa::Pair* b, const isa::Pair* c) noexcept { (void)a; (void)b; (void)c; *out = isa::PsDiv(*a, *b); }
void TPsMadd(isa::Pair* out, const isa::Pair* a, const isa::Pair* b, const isa::Pair* c) noexcept { (void)a; (void)b; (void)c; *out = isa::PsMadd(*a, *b, *c); }
void TPsMsub(isa::Pair* out, const isa::Pair* a, const isa::Pair* b, const isa::Pair* c) noexcept { (void)a; (void)b; (void)c; *out = isa::PsMsub(*a, *b, *c); }
void TPsNmadd(isa::Pair* out, const isa::Pair* a, const isa::Pair* b, const isa::Pair* c) noexcept { (void)a; (void)b; (void)c; *out = isa::PsNmadd(*a, *b, *c); }
void TPsNmsub(isa::Pair* out, const isa::Pair* a, const isa::Pair* b, const isa::Pair* c) noexcept { (void)a; (void)b; (void)c; *out = isa::PsNmsub(*a, *b, *c); }
void TPsMadds0(isa::Pair* out, const isa::Pair* a, const isa::Pair* b, const isa::Pair* c) noexcept { (void)a; (void)b; (void)c; *out = isa::PsMadds0(*a, *b, *c); }
void TPsMadds1(isa::Pair* out, const isa::Pair* a, const isa::Pair* b, const isa::Pair* c) noexcept { (void)a; (void)b; (void)c; *out = isa::PsMadds1(*a, *b, *c); }
void TPsMuls0(isa::Pair* out, const isa::Pair* a, const isa::Pair* b, const isa::Pair* c) noexcept { (void)a; (void)b; (void)c; *out = isa::PsMuls0(*a, *b); }
void TPsMuls1(isa::Pair* out, const isa::Pair* a, const isa::Pair* b, const isa::Pair* c) noexcept { (void)a; (void)b; (void)c; *out = isa::PsMuls1(*a, *b); }
void TPsSum0(isa::Pair* out, const isa::Pair* a, const isa::Pair* b, const isa::Pair* c) noexcept { (void)a; (void)b; (void)c; *out = isa::PsSum0(*a, *b, *c); }
void TPsSum1(isa::Pair* out, const isa::Pair* a, const isa::Pair* b, const isa::Pair* c) noexcept { (void)a; (void)b; (void)c; *out = isa::PsSum1(*a, *b, *c); }
void TPsSel(isa::Pair* out, const isa::Pair* a, const isa::Pair* b, const isa::Pair* c) noexcept { (void)a; (void)b; (void)c; *out = isa::PsSel(*a, *b, *c); }
void TPsRes(isa::Pair* out, const isa::Pair* a, const isa::Pair* b, const isa::Pair* c) noexcept { (void)a; (void)b; (void)c; *out = isa::PsRes(*a); }
void TPsRsqrte(isa::Pair* out, const isa::Pair* a, const isa::Pair* b, const isa::Pair* c) noexcept { (void)a; (void)b; (void)c; *out = isa::PsRsqrte(*a); }
void TPsNeg(isa::Pair* out, const isa::Pair* a, const isa::Pair* b, const isa::Pair* c) noexcept { (void)a; (void)b; (void)c; *out = isa::PsNeg(*a); }
void TPsAbs(isa::Pair* out, const isa::Pair* a, const isa::Pair* b, const isa::Pair* c) noexcept { (void)a; (void)b; (void)c; *out = isa::PsAbs(*a); }
void TPsNabs(isa::Pair* out, const isa::Pair* a, const isa::Pair* b, const isa::Pair* c) noexcept { (void)a; (void)b; (void)c; *out = isa::PsNabs(*a); }
void TPsMerge00(isa::Pair* out, const isa::Pair* a, const isa::Pair* b, const isa::Pair* c) noexcept { (void)a; (void)b; (void)c; *out = isa::PsMerge00(*a, *b); }
void TPsMerge01(isa::Pair* out, const isa::Pair* a, const isa::Pair* b, const isa::Pair* c) noexcept { (void)a; (void)b; (void)c; *out = isa::PsMerge01(*a, *b); }
void TPsMerge10(isa::Pair* out, const isa::Pair* a, const isa::Pair* b, const isa::Pair* c) noexcept { (void)a; (void)b; (void)c; *out = isa::PsMerge10(*a, *b); }
void TPsMerge11(isa::Pair* out, const isa::Pair* a, const isa::Pair* b, const isa::Pair* c) noexcept { (void)a; (void)b; (void)c; *out = isa::PsMerge11(*a, *b); }
int64_t TPsCmp0(const isa::Pair* a, const isa::Pair* b) noexcept { return isa::PsCmp0(*a, *b); }
int64_t TPsCmp1(const isa::Pair* a, const isa::Pair* b) noexcept { return isa::PsCmp1(*a, *b); }

}  // namespace

F64Thunk F64ThunkFor(ir::Op op) noexcept {
    switch (op) {
        case ir::Op::FAdd: return &TFAdd;
        case ir::Op::FSub: return &TFSub;
        case ir::Op::FMul: return &TFMul;
        case ir::Op::FDiv: return &TFDiv;
        case ir::Op::FAddS: return &TFAddS;
        case ir::Op::FSubS: return &TFSubS;
        case ir::Op::FMulS: return &TFMulS;
        case ir::Op::FDivS: return &TFDivS;
        case ir::Op::FMadd: return &TFMadd;
        case ir::Op::FMsub: return &TFMsub;
        case ir::Op::FNmadd: return &TFNmadd;
        case ir::Op::FNmsub: return &TFNmsub;
        case ir::Op::FMaddS: return &TFMaddS;
        case ir::Op::FMsubS: return &TFMsubS;
        case ir::Op::FNmaddS: return &TFNmaddS;
        case ir::Op::FNmsubS: return &TFNmsubS;
        case ir::Op::FNeg: return &TFNeg;
        case ir::Op::FAbs: return &TFAbs;
        case ir::Op::FNabs: return &TFNabs;
        case ir::Op::FSel: return &TFSel;
        case ir::Op::FRsp: return &TFRsp;
        case ir::Op::FRes: return &TFRes;
        case ir::Op::FRsqrte: return &TFRsqrte;
        case ir::Op::FCtiw: return &TFCtiw;
        case ir::Op::FCtiwz: return &TFCtiwz;
        default: return nullptr;
    }
}

PairThunk PairThunkFor(ir::Op op) noexcept {
    switch (op) {
        case ir::Op::PsAdd: return &TPsAdd;
        case ir::Op::PsSub: return &TPsSub;
        case ir::Op::PsMul: return &TPsMul;
        case ir::Op::PsDiv: return &TPsDiv;
        case ir::Op::PsMadd: return &TPsMadd;
        case ir::Op::PsMsub: return &TPsMsub;
        case ir::Op::PsNmadd: return &TPsNmadd;
        case ir::Op::PsNmsub: return &TPsNmsub;
        case ir::Op::PsMadds0: return &TPsMadds0;
        case ir::Op::PsMadds1: return &TPsMadds1;
        case ir::Op::PsMuls0: return &TPsMuls0;
        case ir::Op::PsMuls1: return &TPsMuls1;
        case ir::Op::PsSum0: return &TPsSum0;
        case ir::Op::PsSum1: return &TPsSum1;
        case ir::Op::PsSel: return &TPsSel;
        case ir::Op::PsRes: return &TPsRes;
        case ir::Op::PsRsqrte: return &TPsRsqrte;
        case ir::Op::PsNeg: return &TPsNeg;
        case ir::Op::PsAbs: return &TPsAbs;
        case ir::Op::PsNabs: return &TPsNabs;
        case ir::Op::PsMerge00: return &TPsMerge00;
        case ir::Op::PsMerge01: return &TPsMerge01;
        case ir::Op::PsMerge10: return &TPsMerge10;
        case ir::Op::PsMerge11: return &TPsMerge11;
        default: return nullptr;
    }
}

PairCmpThunk PairCmpThunkFor(ir::Op op) noexcept {
    switch (op) {
        case ir::Op::PsCmp0: return &TPsCmp0;
        case ir::Op::PsCmp1: return &TPsCmp1;
        default: return nullptr;
    }
}

}  // namespace poyopc::backend

using poyopc::Bus;
using poyopc::State;
using poyopc::backend::BusOf;

extern "C" {

int64_t PoyoThunkCmpF(double a, double b) noexcept { return poyopc::isa::CmpF(a, b); }
double PoyoThunkSingleToDouble(uint32_t bits) noexcept { return poyopc::isa::ConvertToDouble(bits); }
uint32_t PoyoThunkDoubleToSingle(double value) noexcept { return poyopc::isa::ConvertToSingle(value); }

// GQR halves: the load half is bits 16-18 (type) and 24-29 (scale), the store half bits 0-2 and 8-13. Known (K)
// forms carry (W) | (type << 1) | (scale << 4) in imm.
void PoyoThunkPsqLoad(State* s, poyopc::isa::Pair* out, uint32_t addr, uint32_t gqr, uint32_t imm,
                      uint32_t known) noexcept {
    const bool w = (imm & 1u) != 0;
    const uint32_t type = known ? (imm >> 1) & 7u : (gqr >> 16) & 7u;
    const uint32_t scale = known ? (imm >> 4) & 63u : (gqr >> 24) & 63u;
    const Bus& bus = BusOf(s);
    uint8_t bytes[8];
    const uint32_t size = poyopc::isa::PsqLoadSize(type, w);
    for (uint32_t i = 0; i < size; ++i) bytes[i] = poyopc::BusRead8(bus, addr + i);
    *out = poyopc::isa::PsqLoadValue(bytes, type, scale, w);
}

void PoyoThunkPsqStore(State* s, const poyopc::isa::Pair* value, uint32_t addr, uint32_t gqr, uint32_t imm,
                       uint32_t known) noexcept {
    const bool w = (imm & 1u) != 0;
    const uint32_t type = known ? (imm >> 1) & 7u : gqr & 7u;
    const uint32_t scale = known ? (imm >> 4) & 63u : (gqr >> 8) & 63u;
    uint8_t bytes[8];
    const uint32_t size = poyopc::isa::PsqStoreValue(bytes, *value, type, scale, w);
    if (size) poyopc::BusWriteBytes(BusOf(s), addr, bytes, size);
}

void PoyoThunkPsqUnpackF64(poyopc::isa::Pair* out, uint64_t bits) noexcept {
    uint8_t bytes[8];
    for (uint32_t i = 0; i < 8; ++i) bytes[i] = static_cast<uint8_t>(bits >> (8 * (7 - i)));
    *out = poyopc::isa::PsqLoadValue(bytes, 0, 0, false);
}

void PoyoThunkPsqUnpackF32(poyopc::isa::Pair* out, uint32_t bits) noexcept {
    uint8_t bytes[4];
    for (uint32_t i = 0; i < 4; ++i) bytes[i] = static_cast<uint8_t>(bits >> (8 * (3 - i)));
    *out = poyopc::isa::PsqLoadValue(bytes, 0, 0, true);
}

uint64_t PoyoThunkPsqPackF64(const poyopc::isa::Pair* value) noexcept {
    uint8_t bytes[8] = {};
    poyopc::isa::PsqStoreValue(bytes, *value, 0, 0, false);
    uint64_t r = 0;
    for (uint32_t i = 0; i < 8; ++i) r = (r << 8) | bytes[i];
    return r;
}

uint32_t PoyoThunkPsqPackF32(const poyopc::isa::Pair* value) noexcept {
    uint8_t bytes[4] = {};
    poyopc::isa::PsqStoreValue(bytes, *value, 0, 0, true);
    uint32_t r = 0;
    for (uint32_t i = 0; i < 4; ++i) r = (r << 8) | bytes[i];
    return r;
}

void PoyoThunkSlowStore(State* s, uint32_t addr, uint64_t value, uint32_t size) noexcept {
    if (size == 0 || size > 8) return;
    uint8_t bytes[8];
    for (uint32_t i = 0; i < size; ++i) bytes[i] = static_cast<uint8_t>(value >> (8 * (size - 1 - i)));
    const Bus& bus = BusOf(s);
    bus.slowStore(bus.user, addr, bytes, size);
}

void PoyoThunkStore(State* s, uint32_t addr, uint64_t value, uint32_t size) noexcept {
    if (size == 0 || size > 8) return;
    uint8_t bytes[8];
    for (uint32_t i = 0; i < size; ++i) bytes[i] = static_cast<uint8_t>(value >> (8 * (size - 1 - i)));
    poyopc::BusWriteBytes(BusOf(s), addr, bytes, size);
}

void PoyoThunkDcbz(State* s, uint32_t addr) noexcept {
    static constexpr uint8_t kZero[32] = {};
    poyopc::BusWriteBytes(BusOf(s), addr & ~31u, kZero, 32);
}

void PoyoThunkInvalidate(State* s, uint32_t addr) noexcept {
    const Bus& bus = BusOf(s);
    if (bus.invalidate) bus.invalidate(bus.user, addr & ~31u, 32);
}

uint32_t PoyoThunkInterp(State* s, uint32_t pc, uint32_t word) noexcept {
    return static_cast<uint32_t>(poyopc::interp::Execute(*s, BusOf(s), pc, word));
}

uint64_t PoyoThunkHelper(State* s, uint64_t inst, uint64_t a, uint64_t b, uint64_t c) noexcept {
    const auto id = static_cast<poyopc::ir::HelperId>(inst & 0xFFFF);
    const poyopc::ir::HelperInfo& h = poyopc::ir::GetHelperInfo(id);
    return h.fn ? h.fn(*s, BusOf(s), static_cast<uint32_t>(inst >> 32), a, b, c) : 0;
}

void PoyoThunkSyncFpEnv(uint32_t fpscr) noexcept { poyopc::isa::ApplyFpscr(fpscr); }

}  // extern "C"
