// PoyoPC: C-ABI entry points that compiled code calls for IR operations a backend implements as a call (all FP and
// paired-single arithmetic at first, quantized memory, store slow paths, cache operations, interpreter fallback,
// helpers). One signature per kind, identical on every host, so a backend's call glue is a handful of patterns:
//
//   F64 ops (FAdd ... FCtiwz, FRsp, FRes, FRsqrte, FSel, FNeg, FAbs, FNabs):
//       double fn(double a, double b, double c)          a, b, c in the first three FP argument registers
//                                                        (SysV xmm0-2, Win64 xmm0-2, AAPCS64 d0-d2); unused ones
//                                                        are ignored. Operand order is the IR's (a, b, c).
//   V128 ops (Ps*):
//       void fn(isa::Pair* out, const isa::Pair* a, const isa::Pair* b, const isa::Pair* c)
//                                                        pointers into State::scratch's thunk area (jit_abi.h
//                                                        kSlotThunkArgs: a at +0, b at +16, c at +32, out at +48),
//                                                        unused ones may be anything.
//   CmpF:  int64_t PoyoThunkCmpF(double a, double b)
//   PsCmp0 / PsCmp1: int64_t fn(const isa::Pair* a, const isa::Pair* b)
//   everything else: the extern "C" functions below.
// Every thunk is noexcept and touches nothing but its arguments, State, guest memory through the State's Bus
// (jit_abi.h kSlotBus) and the host FP environment where documented. They follow the host C ABI's caller-saved
// rules: the backend saves what it needs (ir::Allocation::liveAcross).
#pragma once

#include "ir/ir.h"
#include "isa/fp.h"
#include "poyopc/state.h"

#include <cstdint>

namespace poyopc::backend {

using F64Thunk = double (*)(double a, double b, double c) noexcept;
using PairThunk = void (*)(isa::Pair* out, const isa::Pair* a, const isa::Pair* b, const isa::Pair* c) noexcept;
using PairCmpThunk = int64_t (*)(const isa::Pair* a, const isa::Pair* b) noexcept;

F64Thunk F64ThunkFor(ir::Op op) noexcept;          // nullptr unless op is an F64 arithmetic / sign / estimate op
PairThunk PairThunkFor(ir::Op op) noexcept;        // nullptr unless op is a V128 Ps* op
PairCmpThunk PairCmpThunkFor(ir::Op op) noexcept;  // PsCmp0 / PsCmp1

}  // namespace poyopc::backend

extern "C" {
int64_t PoyoThunkCmpF(double a, double b) noexcept;
double PoyoThunkSingleToDouble(uint32_t bits) noexcept;   // Op::SingleToDouble
uint32_t PoyoThunkDoubleToSingle(double value) noexcept;  // Op::DoubleToSingle
// Op::PsqLoad (imm = the IR imm, gqr = the GQR value) and Op::PsqLoadK (gqr ignored, type/scale from imm).
void PoyoThunkPsqLoad(poyopc::State* s, poyopc::isa::Pair* out, uint32_t addr, uint32_t gqr, uint32_t imm,
                      uint32_t known) noexcept;
// Op::PsqStore / Op::PsqStoreK (known != 0: type/scale from imm). Goes through the Bus (policy, dirty marks).
void PoyoThunkPsqStore(poyopc::State* s, const poyopc::isa::Pair* value, uint32_t addr, uint32_t gqr, uint32_t imm,
                       uint32_t known) noexcept;
// Lowered float PsqLoadK / PsqStoreK conversions (Op::PsqUnpackF* / Op::PsqPackF*).
void PoyoThunkPsqUnpackF64(poyopc::isa::Pair* out, uint64_t bits) noexcept;
void PoyoThunkPsqUnpackF32(poyopc::isa::Pair* out, uint32_t bits) noexcept;
uint64_t PoyoThunkPsqPackF64(const poyopc::isa::Pair* value) noexcept;
uint32_t PoyoThunkPsqPackF32(const poyopc::isa::Pair* value) noexcept;
// A store whose policy byte is nonzero: `value` in host order, its low `size` bytes (1, 2, 4, 8) stored big-endian.
void PoyoThunkSlowStore(poyopc::State* s, uint32_t addr, uint64_t value, uint32_t size) noexcept;
// Any store, exactly as bus.h BusWriteBytes (policy of both ends' pages, slow path, dirty marks of every 64-byte block):
// the general case behind a backend's inline fast path for stores within one 64-byte block of a policy-0 page.
void PoyoThunkStore(poyopc::State* s, uint32_t addr, uint64_t value, uint32_t size) noexcept;
void PoyoThunkDcbz(poyopc::State* s, uint32_t addr) noexcept;        // Op::Dcbz
void PoyoThunkInvalidate(poyopc::State* s, uint32_t addr) noexcept;  // Op::Icbi / Op::DcbFlush
// Op::Interp: runs one instruction in the reference interpreter; returns its ir::ExitReason (0 = continue).
uint32_t PoyoThunkInterp(poyopc::State* s, uint32_t pc, uint32_t word) noexcept;
// Op::CallHelper: `inst` = the CallHelper's imm (HelperId | helper imm << 32).
uint64_t PoyoThunkHelper(poyopc::State* s, uint64_t inst, uint64_t a, uint64_t b, uint64_t c) noexcept;
void PoyoThunkSyncFpEnv(uint32_t fpscr) noexcept;  // Op::SyncFpEnv
}
