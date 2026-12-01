// AArch64 backend execution: compiled code against the IR interpreter (the executable meaning of the IR), on an
// AArch64 host (qemu-user in the a64-linux preset). Every op over operand tables (registers, spilled and
// rematerialized operands), FP ops over special values in every rounding mode with NI on and off, memory (misaligned,
// page / block crossing, mirrors, store-policy slow paths, the window's end, dirty marks), control flow, calls
// between regions (frames, mismatches, the depth guard, stale continuations), hooks, host exits, interpreter exits,
// and random functions (tests/ir_test_support.h's generator and a wider op soup) through the passes, several register
// files and the allocator.
#include "harness.h"
#include "ir_test_support.h"
#include "psq_test_util.h"

#include "backend/a64/a64_backend.h"
#include "backend/backend.h"
#include "backend/common/thunks.h"
#include "ir/builder.h"
#include "ir/helpers.h"
#include "ir/ir_interp.h"
#include "ir/passes.h"
#include "ir/print.h"
#include "ir/regalloc.h"
#include "ir/verify.h"
#include "isa/cr.h"
#include "isa/fpenv.h"
#include "mem/exec_memory.h"
#include "mem/guest_memory.h"
#include "runtime/jit_abi.h"

#include <array>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

using namespace poyo;
using namespace poyo::ir;
using poyo_test_ir::Rng;

namespace {

// ---------------------------------------------------------------------------------------------------------------
// the world: two guest memories (native, reference), one code arena, backends

constexpr uint32_t kMem = 0x80010000u;   // test memory: two pages
constexpr uint32_t kMemBytes = 0x2000u;
constexpr uint32_t kExitPc = 0x80005000u;

struct Event {
    enum Kind : uint8_t { Call, Final } kind;
    uint32_t pc;
};

struct Ctx {
    std::vector<Event> events;
    size_t next = 0;
    std::string error;
    uint32_t lookups = 0;
    uint32_t hooks = 0;
    std::unordered_map<uint32_t, uint32_t> map;  // pc -> code offset
    uint32_t (*hook)(State* s, uint32_t pc) noexcept = nullptr;
    uint32_t slowStores = 0;
    uint32_t invalidates = 0;
};
Ctx g;

struct World {
    std::unique_ptr<GuestMemory> mem, ref;
    std::unique_ptr<ExecMemory> exec;
    std::unique_ptr<backend::Backend> be, beFar, beNoFp;
    backend::StubOffsets stubs;
    uint32_t validity = 0;
    Bus bus, refBus;
};
World* w = nullptr;

uint32_t TestLookup(State* s, uint32_t pc) noexcept {
    ++g.lookups;
    auto it = g.map.find(pc);
    if (it != g.map.end()) return it->second;
    if (g.next < g.events.size() && g.events[g.next].pc == pc) {
        const Event e = g.events[g.next++];
        if (e.kind == Event::Call) return w->stubs.hookStub;
        s->pc = pc;
        return w->stubs.exitStub;
    }
    if (g.error.empty()) {
        char buf[128];
        std::snprintf(buf, sizeof buf, "unexpected dispatch to 0x%08x (event %zu of %zu)", pc, g.next, g.events.size());
        g.error = buf;
    }
    s->pc = pc;
    return w->stubs.exitStub;
}

uint32_t TestHook(State* s, uint32_t pc) noexcept {
    ++g.hooks;
    if (g.hook) return g.hook(s, pc);
    poyo_test_ir::FakeCallee(*s, pc);
    return 0;
}

// FakeInterp, except that the word 0xDEAD00rr leaves with ExitReason rr (State::pc = pc + 4).
ExitReason RefInterp(State& s, const Bus& bus, uint32_t pc, uint32_t word) noexcept {
    if ((word & 0xFFFFFF00u) == 0xDEAD0000u) {
        s.gpr[5] = word;
        s.pc = pc + 4;
        return static_cast<ExitReason>(word & 0xFF);
    }
    return poyo_test_ir::FakeInterp(s, bus, pc, word);
}

uint32_t TestInterp(State* s, uint32_t pc, uint32_t word) noexcept {
    const Bus& bus = *reinterpret_cast<const Bus*>(s->scratch[abi::kSlotBus]);
    return static_cast<uint32_t>(RefInterp(*s, bus, pc, word));
}

void CountingSlowStore(void* user, uint32_t address, const uint8_t* bytes, uint32_t size) noexcept {
    ++g.slowStores;
    GuestMemory::SlowStoreRaw(user, address, bytes, size);
}
void CountingInvalidate(void*, uint32_t, uint32_t) noexcept { ++g.invalidates; }
uint64_t FixedTimebase(void*) noexcept { return 0x0123456789ABCDEFull; }

Bus MakeBus(GuestMemory& m) {
    Bus b = m.MakeBus();
    b.slowStore = &CountingSlowStore;
    b.invalidate = &CountingInvalidate;
    b.timebase = &FixedTimebase;
    return b;
}

World& GetWorld() {
    if (w) return *w;
    w = new World();
    std::string err;
    w->mem = GuestMemory::Create(&err);
    w->ref = GuestMemory::Create(&err);
    if (!w->mem || !w->ref) Fatal("GuestMemory: %s", err.c_str());
    w->exec = ExecMemory::Create(64u << 20, 1u << 20, &err);
    if (!w->exec) Fatal("ExecMemory: %s", err.c_str());
    a64::A64Options o;
    o.interp = &TestInterp;
    w->be = a64::CreateA64Backend(o);
    o.farBranches = true;
    w->beFar = a64::CreateA64Backend(o);
    o.farBranches = false;
    o.nativeFp = false;
    w->beNoFp = a64::CreateA64Backend(o);
    backend::RuntimeSymbols sym;
    sym.lookup = &TestLookup;
    sym.hook = &TestHook;
    if (!w->be->EmitStubs(*w->exec, sym, w->stubs, &err)) Fatal("EmitStubs: %s", err.c_str());
    w->validity = w->exec->AllocData(1, 1);
    *w->exec->Data(w->validity) = 1;
    w->bus = MakeBus(*w->mem);
    w->refBus = MakeBus(*w->ref);
    PublishOffset(w->mem->DispatchEntry(abi::kSentinelPc), w->stubs.sentinelStub);
    return *w;
}

void ResetArenaIfFull() {
    if (w->exec->codeUsed() > (48u << 20)) w->exec->Reset(w->stubs.end);
}

// Compiles f (already verified) with `target`; returns the code offset or ExecMemory::kNoSpace (allocation failure
// is reported through *skipped, an error through CHECK).
uint32_t CompileWith(backend::Backend& be, const Function& f, const TargetRegs& target, Allocation& alloc,
                     bool* skipped = nullptr) {
    std::string err;
    if (!Allocate(f, target, alloc, &err)) {
        if (skipped) *skipped = true;
        else CHECK_MSG(false, "allocate: %s", err.c_str());
        return ExecMemory::kNoSpace;
    }
    if (!CheckAllocation(f, target, alloc, &err)) {
        CHECK_MSG(false, "check allocation: %s\n%s", err.c_str(), Print(f).c_str());
        return ExecMemory::kNoSpace;
    }
    ResetArenaIfFull();
    backend::RegionEnv env;
    env.exec = w->exec.get();
    env.stubs = w->stubs;
    env.validityData = w->validity;
    backend::CompiledCode code;
    if (!be.Compile(f, alloc, env, code, &err)) {
        CHECK_MSG(false, "compile: %s\n%s", err.c_str(), Print(f).c_str());
        return ExecMemory::kNoSpace;
    }
    return code.offset;
}

using EnterFn = uint32_t (*)(State*, uint8_t*, uint32_t);

__attribute__((no_sanitize("function"))) uint32_t Enter(State& s, uint32_t offset) {
    s.scratch[abi::kSlotBus] = reinterpret_cast<uint64_t>(&w->bus);
    const auto fn = reinterpret_cast<EnterFn>(reinterpret_cast<uintptr_t>(w->exec->Executable(w->stubs.trampoline)));
    isa::FpEnvScope env(s.fpscr);
    return fn(&s, w->mem->base(), offset);
}

void SetMemory(Rng& rng) {
    uint8_t bytes[kMemBytes];
    for (uint32_t i = 0; i < kMemBytes; i += 4) {
        const uint32_t v = static_cast<uint32_t>(rng.Next());
        std::memcpy(bytes + i, &v, 4);
    }
    w->mem->Write(kMem, bytes, kMemBytes);
    w->ref->Write(kMem, bytes, kMemBytes);
    const uint32_t first = (kMem & layout::kWindowMask) >> layout::kDirtyShift;
    std::memset(w->mem->DirtyMap() + first, 0, kMemBytes >> layout::kDirtyShift);
    std::memset(w->ref->DirtyMap() + first, 0, kMemBytes >> layout::kDirtyShift);
    std::memset(w->mem->DirtyMap(), 0, 64);  // dirty[0..]: the wrap test's MEM1 bytes at 0
    std::memset(w->ref->DirtyMap(), 0, 64);
}

bool SameMemory(std::string* diff) {
    uint8_t a[kMemBytes], b[kMemBytes];
    w->mem->Read(kMem, a, kMemBytes);
    w->ref->Read(kMem, b, kMemBytes);
    for (uint32_t i = 0; i < kMemBytes; ++i)
        if (a[i] != b[i]) {
            char buf[96];
            std::snprintf(buf, sizeof buf, "memory 0x%08x: %02x vs %02x (native vs reference)", kMem + i, a[i], b[i]);
            *diff = buf;
            return false;
        }
    const uint32_t first = (kMem & layout::kWindowMask) >> layout::kDirtyShift;
    for (uint32_t i = 0; i < (kMemBytes >> layout::kDirtyShift); ++i)
        if (w->mem->DirtyMap()[first + i] != w->ref->DirtyMap()[first + i]) {
            char buf[96];
            std::snprintf(buf, sizeof buf, "dirty byte of 0x%08x: %u vs %u", kMem + 64 * i, w->mem->DirtyMap()[first + i],
                          w->ref->DirtyMap()[first + i]);
            *diff = buf;
            return false;
        }
    for (uint32_t i = 0; i < 64; ++i)
        if (w->mem->DirtyMap()[i] != w->ref->DirtyMap()[i]) {
            *diff = "dirty map at window offset 0";
            return false;
        }
    return true;
}

// ---------------------------------------------------------------------------------------------------------------
// reference run with the native code's call semantics

struct RefOutcome {
    bool hostExit = false;
    bool returned = false;  // reached the sentinel (a dispatch to kSentinelPc): the trampoline returns kStatusReturned
    ExitReason reason = ExitReason::None;
    uint32_t pc = 0;
    bool bad = false;  // step limit
    std::vector<Event> events;
};

RefOutcome RunReference(const Function& f, State& s, InterpHook interp = &RefInterp) {
    RefOutcome out;
    IrInterpOptions opt;
    opt.interp = interp;
    opt.maxSteps = 1u << 20;
    isa::FpEnvScope env(s.fpscr);
    BlockId start = 0;
    for (int calls = 0; calls < 10000; ++calls) {
        const IrResult r = RunIr(f, s, w->refBus, start, opt);
        switch (r.kind) {
            case IrExitKind::Call:
            case IrExitKind::CallIndirect:
                if ((r.target & layout::kWindowMask & ~3u) == (abi::kSentinelPc & layout::kWindowMask)) {
                    out.returned = true;  // the call dispatches to the sentinel stub (its frame stays): exit
                    return out;
                }
                out.events.push_back(Event{Event::Call, r.target});
                poyo_test_ir::FakeCallee(s, r.target);
                if (s.lr == r.retPc) {
                    start = r.cont;
                    continue;
                }
                s.pc = out.pc = s.lr;
                if ((s.lr & layout::kWindowMask & ~3u) == (abi::kSentinelPc & layout::kWindowMask)) {
                    out.returned = true;
                    return out;
                }
                out.events.push_back(Event{Event::Final, s.lr});  // the callee's blr mismatches: dispatch(LR)
                return out;
            case IrExitKind::HostExit:
                out.hostExit = true;
                out.reason = r.reason;
                out.pc = r.target;
                return out;
            case IrExitKind::StepLimit: out.bad = true; return out;
            default:
                out.pc = r.target;
                if ((r.target & layout::kWindowMask & ~3u) == (abi::kSentinelPc & layout::kWindowMask)) {
                    out.returned = true;  // a matching return to, or a dispatch to, the sentinel frame
                    return out;
                }
                out.events.push_back(Event{Event::Final, r.target});
                return out;
        }
    }
    out.bad = true;
    return out;
}

// Runs compiled code at `offset` on `native` and the reference on `ref` (equal states, equal memories), compares.
bool Differential(const Function& f, uint32_t offset, State& native, State& ref, const char* what,
                  InterpHook refInterp = &RefInterp) {
    const RefOutcome ro = RunReference(f, ref, refInterp);
    if (ro.bad) return true;  // a non-terminating random function: not comparable
    const uint32_t refSlow = g.slowStores, refInv = g.invalidates;
    g.slowStores = g.invalidates = 0;
    g.events = ro.events;
    g.next = 0;
    g.error.clear();
    const uint32_t status = Enter(native, offset);
    std::string diff;
    bool ok = g.error.empty();
    if (!ok) diff = g.error;
    if (ok && g.next != g.events.size()) {
        ok = false;
        diff = "not every expected dispatch happened";
    }
    if (ok) {
        if (ro.hostExit) {
            if (status != abi::kStatusHostExit || native.scratch[abi::kSlotExitReason] != static_cast<uint64_t>(ro.reason)) {
                ok = false;
                char buf[96];
                std::snprintf(buf, sizeof buf, "status %u reason %" PRIu64 ", expected host exit %u", status,
                              native.scratch[abi::kSlotExitReason], static_cast<uint32_t>(ro.reason));
                diff = buf;
            }
        } else if (ro.returned) {
            if (status != abi::kStatusReturned) {
                ok = false;
                diff = "status " + std::to_string(status) + ", expected returned";
            }
            native.pc = ref.pc;  // compiled code does not write State::pc on a return to the sentinel
        } else if (status != abi::kStatusStop) {
            ok = false;
            diff = "status " + std::to_string(status) + ", expected stop";
        }
    }
    if (ok && !poyo_test_ir::SameState(native, ref, &diff)) ok = false;
    if (ok && !SameMemory(&diff)) ok = false;
    if (ok && (g.slowStores != refSlow || g.invalidates != refInv)) {
        ok = false;
        diff = "slow stores " + std::to_string(g.slowStores) + " vs " + std::to_string(refSlow) + ", invalidates " +
               std::to_string(g.invalidates) + " vs " + std::to_string(refInv);
    }
    if (!ok) {
        CHECK_MSG(false, "%s: %s", what, diff.c_str());
        std::fprintf(stderr, "%s\n", Print(f).c_str());
    }
    return ok;
}

// The reference's bus counters run first: reset them before each differential run.
void ResetCounters() { g.slowStores = g.invalidates = 0; }

// Runs one state through both (copying it), from equal memories.
bool RunBoth(const Function& f, uint32_t offset, const State& s0, const char* what, Rng* memRng = nullptr,
             InterpHook refInterp = &RefInterp) {
    if (memRng) SetMemory(*memRng);
    State a = s0, b = s0;
    ResetCounters();
    return Differential(f, offset, a, b, what, refInterp);
}

// ---------------------------------------------------------------------------------------------------------------
// register files

TargetRegs Restricted(const TargetRegs& full, std::initializer_list<uint8_t> ints, std::initializer_list<uint8_t> vecs) {
    TargetRegs t = full;
    t.intRegs.assign(ints.begin(), ints.end());
    t.vecRegs.assign(vecs.begin(), vecs.end());
    return t;
}

// ---------------------------------------------------------------------------------------------------------------
// value tables

const uint32_t kI32[] = {0, 1, 2, 3, 5, 7, 31, 32, 33, 63, 64, 0x7FFFFFFFu, 0x80000000u, 0x80000001u, 0xFFFFFFFFu,
                         0xFFFFFFFEu, 0x8000u, 0xFFFF8000u, 0x7FFFu, 0xFFFFu, 0x80u, 0xFFu, 0x12345678u, 0xDEADBEEFu,
                         0x40000000u, 0xC0000000u, 0x00000FFFu, 0xFFFFF001u};

std::vector<int64_t> CrvValues() {
    std::vector<int64_t> v;
    for (uint32_t n = 0; n < 16; ++n) v.push_back(isa::CrvFromNibble(n));
    for (uint32_t a : {0u, 1u, 0x80000000u, 0xFFFFFFFFu, 7u})
        for (uint32_t b : {0u, 1u, 0x7FFFFFFFu, 0xFFFFFFFFu}) {
            v.push_back(isa::CrvCompare(static_cast<int32_t>(a), static_cast<int32_t>(b)));
            v.push_back(isa::CrvCompare(a, b));
        }
    for (uint64_t x : {uint64_t{0}, uint64_t{1}, ~uint64_t{0}, uint64_t{1} << 63, (uint64_t{1} << 63) - 1,
                       uint64_t{1} << 62, uint64_t{1} << 59, (uint64_t{1} << 62) | (uint64_t{1} << 59),
                       uint64_t{1} << 32, uint64_t{0xFFFFFFFF00000000}, uint64_t{0x8800000100000001}})
        v.push_back(static_cast<int64_t>(x));
    return v;
}

std::vector<uint64_t> F64Values() {
    std::vector<uint64_t> v = {
        0x0000000000000000ull, 0x8000000000000000ull, 0x3FF0000000000000ull, 0xBFF0000000000000ull,
        0x3FF8000000000000ull, 0x4000000000000000ull, 0x3FD5555555555555ull, 0x400921FB54442D18ull,
        0x0000000000000001ull, 0x8000000000000001ull, 0x000FFFFFFFFFFFFFull, 0x800FFFFFFFFFFFFFull,
        0x0010000000000000ull, 0x8010000000000000ull, 0x0010000000000001ull, 0x0018000000000000ull,
        0x7FEFFFFFFFFFFFFFull, 0xFFEFFFFFFFFFFFFFull, 0x7FF0000000000000ull, 0xFFF0000000000000ull,
        0x7FF8000000000000ull, 0x7FF8000000000001ull, 0xFFF8000000000000ull, 0x7FF0000000000001ull,
        0xFFF4000000000123ull, 0x47EFFFFFE0000000ull, 0x3810000000000000ull, 0x380FFFFFFFFFFFFFull,
        0x36A0000000000000ull, 0x1FF0000000000000ull, 0x1FFFFFFFFFFFFFFFull, 0x2000000000000000ull,
        0x2000000000000001ull, 0x5FE0000000000000ull, 0x5FEFFFFFFFFFFFFFull, 0x3FF0000000000001ull,
        0x3FEFFFFFFFFFFFFFull, 0x41DFFFFFFFC00000ull, 0xC1E0000000000000ull, 0x41E0000000000000ull,
        0x3FE0000000000000ull, 0xBFE0000000000001ull, 0x7E37E43C8800759Cull, 0x01A56E1FC2F8F359ull,
        0x3CB0000000000000ull, 0x4330000000000000ull,
    };
    return v;
}

uint64_t RandomF64(Rng& rng) {
    switch (rng.Below(4)) {
        case 0: return rng.Next();
        case 1: return (rng.Next() & 0x800FFFFFFFFFFFFFull) | (uint64_t{1023 + rng.Below(64) - 32} << 52);
        case 2: return (rng.Next() & 0x800FFFFFFFFFFFFFull) | (uint64_t{rng.Below(80)} << 52);  // tiny
        default: return (rng.Next() & 0x800FFFFFFFFFFFFFull) | (uint64_t{0x380 + rng.Below(0x20)} << 52);
    }
}

// ---------------------------------------------------------------------------------------------------------------
// one-op functions: operands from registers (or constants), result into a register, then Exit

Reg OperandReg(Type t, uint32_t i) {
    switch (t) {
        case Type::I32: return GprReg(3 + i);
        case Type::I64: return CrReg(1 + i);
        default: return FprReg(1 + i);
    }
}

struct OneOp {
    Op op;
    Type type;          // result type
    Type operand[3];    // Type::None for unused
    uint64_t imm = 0;
    int constIndex = -1;  // which operand is a constant (ConstI32 / ConstI64 / ConstF64)
    uint64_t constValue = 0;
};

Function BuildOneOp(const OneOp& o) {
    Builder b(0x80003000u);
    b.NoteCode(0x80003000u);
    ValueId ops[3] = {kNoValue, kNoValue, kNoValue};
    for (uint32_t i = 0; i < 3; ++i) {
        const Type t = o.operand[i];
        if (t == Type::None) continue;
        if (static_cast<int>(i) == o.constIndex) {
            ops[i] = t == Type::I32 ? b.ConstI32(static_cast<uint32_t>(o.constValue))
                     : t == Type::I64 ? b.ConstI64(o.constValue)
                                      : b.ConstF64Bits(o.constValue);
            continue;
        }
        const ValueId r = b.Get(OperandReg(t, i));
        ops[i] = t == Type::F64 ? b.Ps0(r) : r;
    }
    const ValueId res = o.op == Op::CallHelper
                            ? b.CallHelper(static_cast<HelperId>(o.imm & 0xFFFF), static_cast<uint32_t>(o.imm >> 32),
                                           ops[0], ops[1], ops[2])
                            : b.Emit(o.op, o.type, ops[0], ops[1], ops[2], o.imm);
    switch (o.type) {
        case Type::I32: b.Set(GprReg(10), res); break;
        case Type::I64: b.Set(CrReg(5), res); break;
        case Type::F64: b.Set(FprReg(10), b.InsertPs0(b.Get(FprReg(10)), res)); break;
        case Type::V128: b.Set(FprReg(10), res); break;
        default: break;
    }
    b.Exit(kExitPc);
    Function f = b.Finish();
    std::string err;
    if (!Verify(f, &err)) Fatal("BuildOneOp(%s): %s", OpName(o.op), err.c_str());
    return f;
}

void BaseState(State& s, Rng& rng) { poyo_test_ir::RandomState(s, rng); }

void SetOperand(State& s, Type t, uint32_t i, uint64_t lo, uint64_t hi) {
    switch (t) {
        case Type::I32: s.gpr[3 + i] = static_cast<uint32_t>(lo); break;
        case Type::I64: s.cr[1 + i] = static_cast<int64_t>(lo); break;
        case Type::F64: s.fpr[1 + i].ps0 = lo; break;
        case Type::V128:
            s.fpr[1 + i].ps0 = lo;
            s.fpr[1 + i].ps1 = hi;
            break;
        default: break;
    }
}

struct Variant {
    const char* name;
    backend::Backend* be;
    TargetRegs target;
};

std::vector<Variant> Variants() {
    World& wd = GetWorld();
    const TargetRegs& full = wd.be->Target();
    return {
        {"regs", wd.be.get(), full},
        {"spill", wd.be.get(), Restricted(full, {0}, {0})},
        {"far", wd.beFar.get(), Restricted(full, {19, 5}, {26})},
    };
}

// Runs an op over `cases` operand sets (lo/hi per operand) in every variant, `fpscrs` modes each.
uint64_t RunOneOp(const OneOp& o, const std::vector<std::array<uint64_t, 6>>& cases, const std::vector<uint32_t>& fpscrs,
                  uint64_t seed, int* failures) {
    const Function f = BuildOneOp(o);
    uint64_t runs = 0;
    for (const Variant& var : Variants()) {
        Allocation alloc;
        bool skipped = false;
        const uint32_t off = CompileWith(*var.be, f, var.target, alloc, &skipped);
        if (off == ExecMemory::kNoSpace) {
            if (!skipped) ++*failures;
            continue;
        }
        Rng rng(seed);
        for (const auto& c : cases) {
            for (uint32_t fpscr : fpscrs) {
                State s;
                BaseState(s, rng);
                s.fpscr = fpscr;
                for (uint32_t i = 0; i < 3; ++i) SetOperand(s, o.operand[i], i, c[2 * i], c[2 * i + 1]);
                char what[96];
                std::snprintf(what, sizeof what, "%s [%s] fpscr %x ops %016" PRIx64 " %016" PRIx64 " %016" PRIx64,
                              OpName(o.op), var.name, fpscr, c[0], c[2], c[4]);
                ++runs;
                if (!RunBoth(f, off, s, what) && ++*failures > 10) return runs;
            }
        }
    }
    return runs;
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------------
// integer, CR and move ops

TEST(A64IntOps) {
    GetWorld();
    int failures = 0;
    uint64_t runs = 0;
    Rng rng(poyo_test::Seed() ^ 0x1001);
    std::vector<std::array<uint64_t, 6>> pairs;
    for (uint32_t a : kI32)
        for (uint32_t b : kI32) pairs.push_back({a, 0, b, 0, 0, 0});
    for (int i = 0; i < 200; ++i) pairs.push_back({rng.Next() & 0xFFFFFFFFu, 0, rng.Next() & 0xFFFFFFFFu, 0, 0, 0});
    const std::vector<uint32_t> one = {0};
    const Op bin[] = {Op::Add, Op::Sub, Op::Mul, Op::MulHS, Op::MulHU, Op::DivS, Op::DivU, Op::And, Op::Or, Op::Xor,
                      Op::AndC, Op::OrC, Op::Nand, Op::Nor, Op::Eqv, Op::Shl, Op::Shr, Op::Sar, Op::Rotl,
                      Op::CarryAdd, Op::OvAdd, Op::OvSub, Op::OvMul, Op::OvDivS, Op::OvDivU, Op::CarrySar};
    for (Op op : bin) {
        OneOp o{op, Type::I32, {Type::I32, Type::I32, Type::None}};
        runs += RunOneOp(o, pairs, one, 1, &failures);
        // b as a rematerialized constant (immediate forms)
        for (uint32_t k : kI32) {
            OneOp oc = o;
            oc.constIndex = 1;
            oc.constValue = k;
            std::vector<std::array<uint64_t, 6>> as;
            for (uint32_t a : kI32) as.push_back({a, 0, k, 0, 0, 0});
            runs += RunOneOp(oc, as, one, 2, &failures);
        }
        if (failures > 10) break;
    }
    for (Op op : {Op::Cntlz, Op::Extsb, Op::Extsh, Op::Neg, Op::Not, Op::ZExt}) {
        OneOp o{op, op == Op::ZExt ? Type::I64 : Type::I32, {Type::I32, Type::None, Type::None}};
        runs += RunOneOp(o, pairs, one, 3, &failures);
    }
    for (Op op : {Op::ShlI, Op::ShrI, Op::SarI, Op::RotlI, Op::CarrySarI}) {
        std::vector<std::array<uint64_t, 6>> as;
        for (uint32_t a : kI32) as.push_back({a, 0, 0, 0, 0, 0});
        for (uint32_t sh = 0; sh < 32; ++sh) {
            OneOp o{op, Type::I32, {Type::I32, Type::None, Type::None}, sh};
            runs += RunOneOp(o, as, one, 4, &failures);
        }
    }
    {  // three operands; the carry both 0/1 and arbitrary
        std::vector<std::array<uint64_t, 6>> tri;
        for (uint32_t a : kI32)
            for (uint32_t b : kI32)
                for (uint32_t c : {0u, 1u}) tri.push_back({a, 0, b, 0, c, 0});
        for (int i = 0; i < 300; ++i)
            tri.push_back({rng.Next() & 0xFFFFFFFFu, 0, rng.Next() & 0xFFFFFFFFu, 0, rng.Next() & 0xFFFFFFFFu, 0});
        for (Op op : {Op::Adde, Op::CarryAdde, Op::OvAdde}) {
            OneOp o{op, Type::I32, {Type::I32, Type::I32, Type::I32}};
            runs += RunOneOp(o, tri, one, 5, &failures);
        }
    }
    std::printf("  %" PRIu64 " runs\n", runs);
    CHECK_EQ(failures, 0);
}

TEST(A64CrOps) {
    GetWorld();
    int failures = 0;
    uint64_t runs = 0;
    const std::vector<uint32_t> one = {0};
    const std::vector<int64_t> crv = CrvValues();
    std::vector<std::array<uint64_t, 6>> pairs;
    for (uint32_t a : kI32)
        for (uint32_t b : kI32) pairs.push_back({a, 0, b, 0, 0, 0});
    for (Op op : {Op::CmpS, Op::CmpU}) {
        OneOp o{op, Type::I64, {Type::I32, Type::I32, Type::None}};
        runs += RunOneOp(o, pairs, one, 11, &failures);
        for (uint32_t k : kI32) {
            OneOp oc = o;
            oc.constIndex = 1;
            oc.constValue = k;
            std::vector<std::array<uint64_t, 6>> as;
            for (uint32_t a : kI32) as.push_back({a, 0, k, 0, 0, 0});
            runs += RunOneOp(oc, as, one, 12, &failures);
        }
    }
    std::vector<std::array<uint64_t, 6>> cr1, crI;
    for (int64_t c : crv) cr1.push_back({static_cast<uint64_t>(c), 0, 0, 0, 0, 0});
    for (int64_t c : crv)
        for (uint32_t b : {0u, 1u, 2u, 0x80000000u}) crI.push_back({static_cast<uint64_t>(c), 0, b, 0, 0, 0});
    for (uint32_t bit = 0; bit < 4; ++bit) {
        runs += RunOneOp(OneOp{Op::CrBit, Type::I32, {Type::I64, Type::None, Type::None}, bit}, cr1, one, 13, &failures);
        runs += RunOneOp(OneOp{Op::CrSetBit, Type::I64, {Type::I64, Type::I32, Type::None}, bit}, crI, one, 14,
                         &failures);
    }
    runs += RunOneOp(OneOp{Op::CrNibble, Type::I32, {Type::I64, Type::None, Type::None}}, cr1, one, 15, &failures);
    runs += RunOneOp(OneOp{Op::Trunc, Type::I32, {Type::I64, Type::None, Type::None}}, cr1, one, 15, &failures);
    runs += RunOneOp(OneOp{Op::BitsToF64, Type::F64, {Type::I64, Type::None, Type::None}}, cr1, one, 15, &failures);
    runs += RunOneOp(OneOp{Op::CrWithSo, Type::I64, {Type::I64, Type::I32, Type::None}}, crI, one, 16, &failures);
    std::vector<std::array<uint64_t, 6>> nib;
    for (uint32_t n = 0; n < 64; ++n) nib.push_back({n * 0x01010101u ^ (n << 4), 0, 0, 0, 0, 0});
    runs += RunOneOp(OneOp{Op::CrFromNibble, Type::I64, {Type::I32, Type::None, Type::None}}, nib, one, 17, &failures);
    {  // Select of every type
        Rng rng(99);
        std::vector<std::array<uint64_t, 6>> sel;
        for (uint32_t c : {0u, 1u, 0x80000000u, 2u})
            for (int i = 0; i < 8; ++i) sel.push_back({c, 0, rng.Next(), rng.Next(), rng.Next(), rng.Next()});
        for (Type t : {Type::I32, Type::I64, Type::F64, Type::V128}) {
            runs += RunOneOp(OneOp{Op::Select, t, {Type::I32, t, t}}, sel, one, 18, &failures);
            for (int ci = 1; ci <= 2; ++ci) {
                if (t == Type::V128) break;
                for (uint64_t k : {uint64_t{0}, uint64_t{7}, uint64_t{0xFFFFFFFF}, uint64_t{0x123456789}}) {
                    OneOp o{Op::Select, t, {Type::I32, t, t}};
                    o.constIndex = ci;
                    o.constValue = t == Type::I32 ? (k & 0xFFFFFFFFu) : k;
                    runs += RunOneOp(o, sel, one, 19, &failures);
                }
            }
        }
    }
    {
        std::vector<std::array<uint64_t, 6>> fv;
        for (uint64_t x : F64Values()) fv.push_back({x, 0, 0, 0, 0, 0});
        runs += RunOneOp(OneOp{Op::F64ToBits, Type::I64, {Type::F64, Type::None, Type::None}}, fv, one, 20, &failures);
    }
    std::printf("  %" PRIu64 " runs\n", runs);
    CHECK_EQ(failures, 0);
}

// ---------------------------------------------------------------------------------------------------------------
// floating point and paired single

TEST(A64FpOps) {
    GetWorld();
    int failures = 0;
    uint64_t runs = 0;
    std::vector<uint32_t> modes;
    for (uint32_t m = 0; m < 8; ++m) modes.push_back(m);  // RN 0..3, NI off / on
    const std::vector<uint64_t> fv = F64Values();
    Rng rng(poyo_test::Seed() ^ 0x2002);
    std::vector<std::array<uint64_t, 6>> pairs;
    for (uint64_t a : fv)
        for (uint64_t b : fv) pairs.push_back({a, 0, b, 0, 0, 0});
    for (int i = 0; i < 400; ++i) pairs.push_back({RandomF64(rng), 0, RandomF64(rng), 0, 0, 0});
    std::vector<std::array<uint64_t, 6>> triples;
    for (int i = 0; i < 1500; ++i) {
        auto pick = [&] { return rng.Chance(40) ? fv[rng.Below(static_cast<uint32_t>(fv.size()))] : RandomF64(rng); };
        triples.push_back({pick(), 0, pick(), 0, pick(), 0});
    }
    std::vector<std::array<uint64_t, 6>> singles;
    for (uint64_t a : fv) singles.push_back({a, 0, 0, 0, 0, 0});
    for (int i = 0; i < 300; ++i) singles.push_back({RandomF64(rng), 0, 0, 0, 0, 0});

    const Type F = Type::F64, N = Type::None;
    for (Op op : {Op::FAdd, Op::FSub, Op::FMul, Op::FDiv, Op::FAddS, Op::FSubS, Op::FMulS, Op::FDivS, Op::CmpF}) {
        runs += RunOneOp(OneOp{op, op == Op::CmpF ? Type::I64 : F, {F, F, N}}, pairs, modes, 21, &failures);
        if (failures > 10) break;
    }
    for (Op op : {Op::FMadd, Op::FMsub, Op::FNmadd, Op::FNmsub, Op::FMaddS, Op::FMsubS, Op::FNmaddS, Op::FNmsubS,
                  Op::FSel})
        runs += RunOneOp(OneOp{op, F, {F, F, F}}, triples, modes, 22, &failures);
    for (Op op : {Op::FNeg, Op::FAbs, Op::FNabs, Op::FRsp, Op::FRes, Op::FRsqrte, Op::FCtiw, Op::FCtiwz})
        runs += RunOneOp(OneOp{op, F, {F, N, N}}, singles, modes, 23, &failures);
    {  // constants as FP operands (rematerialized, incl. +0.0)
        for (uint64_t k : {uint64_t{0}, uint64_t{0x3FF0000000000000}, uint64_t{0x7FF8000000000001},
                           uint64_t{0x0000000000000001}}) {
            OneOp o{Op::FAdd, F, {F, F, N}};
            o.constIndex = 1;
            o.constValue = k;
            runs += RunOneOp(o, singles, modes, 24, &failures);
            OneOp s{Op::FSel, F, {F, F, F}};
            s.constIndex = 0;
            s.constValue = k;
            runs += RunOneOp(s, triples, {0}, 24, &failures);
        }
    }
    {  // conversions
        std::vector<std::array<uint64_t, 6>> bits;
        for (uint32_t x : {0u, 0x80000000u, 0x3F800000u, 0x7F800000u, 0xFF800000u, 0x7FC00000u, 0x7F800001u, 0x00000001u,
                           0x807FFFFFu, 0x00800000u, 0x7F7FFFFFu})
            bits.push_back({x, 0, 0, 0, 0, 0});
        for (int i = 0; i < 300; ++i) bits.push_back({rng.Next() & 0xFFFFFFFFu, 0, 0, 0, 0, 0});
        runs += RunOneOp(OneOp{Op::SingleToDouble, F, {Type::I32, N, N}}, bits, modes, 25, &failures);
        runs += RunOneOp(OneOp{Op::DoubleToSingle, Type::I32, {F, N, N}}, singles, modes, 26, &failures);
    }
    std::printf("  %" PRIu64 " runs\n", runs);
    CHECK_EQ(failures, 0);
}

TEST(A64PairedOps) {
    GetWorld();
    int failures = 0;
    uint64_t runs = 0;
    std::vector<uint32_t> modes = {0, 1, 2, 3, 4, 7};
    const std::vector<uint64_t> fv = F64Values();
    Rng rng(poyo_test::Seed() ^ 0x3003);
    auto pick = [&] { return rng.Chance(50) ? fv[rng.Below(static_cast<uint32_t>(fv.size()))] : RandomF64(rng); };
    std::vector<std::array<uint64_t, 6>> cases;
    for (int i = 0; i < 1200; ++i) cases.push_back({pick(), pick(), pick(), pick(), pick(), pick()});
    const Type P = Type::V128, N = Type::None;
    for (Op op : {Op::PsAdd, Op::PsSub, Op::PsMul, Op::PsDiv, Op::PsMuls0, Op::PsMuls1, Op::PsMerge00, Op::PsMerge01,
                  Op::PsMerge10, Op::PsMerge11})
        runs += RunOneOp(OneOp{op, P, {P, P, N}}, cases, modes, 31, &failures);
    for (Op op : {Op::PsMadd, Op::PsMsub, Op::PsNmadd, Op::PsNmsub, Op::PsMadds0, Op::PsMadds1, Op::PsSum0,
                  Op::PsSum1, Op::PsSel})
        runs += RunOneOp(OneOp{op, P, {P, P, P}}, cases, modes, 32, &failures);
    for (Op op : {Op::PsRes, Op::PsRsqrte, Op::PsNeg, Op::PsAbs, Op::PsNabs})
        runs += RunOneOp(OneOp{op, P, {P, N, N}}, cases, modes, 33, &failures);
    for (Op op : {Op::PsCmp0, Op::PsCmp1}) runs += RunOneOp(OneOp{op, Type::I64, {P, P, N}}, cases, {0}, 34, &failures);
    runs += RunOneOp(OneOp{Op::Ps0, Type::F64, {P, N, N}}, cases, {0}, 35, &failures);
    runs += RunOneOp(OneOp{Op::Ps1, Type::F64, {P, N, N}}, cases, {0}, 35, &failures);
    runs += RunOneOp(OneOp{Op::InsertPs0, P, {P, Type::F64, N}}, cases, {0}, 35, &failures);
    runs += RunOneOp(OneOp{Op::Dup, P, {Type::F64, N, N}}, cases, {0}, 35, &failures);
    runs += RunOneOp(OneOp{Op::MakePair, P, {Type::F64, Type::F64, N}}, cases, {0}, 35, &failures);
    std::printf("  %" PRIu64 " runs\n", runs);
    CHECK_EQ(failures, 0);
}

// frC with single-precision provenance (ir::SingleLanes): FMulS / PsMul / PsMuls0 / PsMuls1 skip Force25Bit for the
// lanes already single and must still equal the reference (which always applies it). frC comes from single bits in
// r3 / r4 (SingleToDouble: specials, denormals, NaNs), single in both lanes, only ps0 or only ps1.
TEST(A64FpSingleProvenance) {
    GetWorld();
    int failures = 0;
    uint64_t runs = 0;
    Rng rng(poyo_test::Seed() ^ 0x5005);
    const std::vector<uint64_t> fv = F64Values();
    auto single = [&]() -> uint32_t {
        switch (rng.Below(5)) {
            case 0: return 0x7F800000u | (static_cast<uint32_t>(rng.Next()) & 0x807FFFFFu);
            case 1: return static_cast<uint32_t>(rng.Next()) & 0x807FFFFFu;
            case 2: return (static_cast<uint32_t>(rng.Next()) & 0x807FFFFFu) | ((0x70u + rng.Below(32)) << 23);
            default: return static_cast<uint32_t>(rng.Next());
        }
    };
    auto f64 = [&] { return rng.Chance(40) ? fv[rng.Below(static_cast<uint32_t>(fv.size()))] : RandomF64(rng); };
    for (Op op : {Op::FMulS, Op::PsMul, Op::PsMuls0, Op::PsMuls1}) {
        const bool scalar = op == Op::FMulS;
        for (int shape = 0; shape < (scalar ? 1 : 3); ++shape) {
            Builder b(0x80003000u);
            b.NoteCode(0x80003000u);
            const ValueId s0 = b.SingleToDouble(b.Get(GprReg(3)));
            const ValueId s1 = b.SingleToDouble(b.Get(GprReg(4)));
            ValueId c;
            if (scalar) c = s0;
            else if (shape == 0) c = b.MakePair(s0, s1);
            else if (shape == 1) c = b.InsertPs0(b.Get(FprReg(2)), s0);
            else c = b.MakePair(b.Ps0(b.Get(FprReg(2))), s1);
            const ValueId a = scalar ? b.Ps0(b.Get(FprReg(1))) : b.Get(FprReg(1));
            const ValueId r = b.Emit(op, scalar ? Type::F64 : Type::V128, a, c);
            b.Set(FprReg(4), scalar ? b.Dup(r) : r);
            b.Exit(0x80004000u);
            const Function f = b.Finish();
            for (const Variant& var : Variants()) {
                Allocation alloc;
                bool skipped = false;
                const uint32_t off = CompileWith(*var.be, f, var.target, alloc, &skipped);
                if (off == ExecMemory::kNoSpace) {
                    if (!skipped) ++failures;
                    continue;
                }
                for (int run = 0; run < 400 && failures <= 10; ++run) {
                    State s;
                    BaseState(s, rng);
                    s.fpscr = rng.Below(8);
                    s.gpr[3] = single();
                    s.gpr[4] = single();
                    for (int k = 1; k <= 2; ++k) {
                        s.fpr[k].ps0 = f64();
                        s.fpr[k].ps1 = f64();
                    }
                    char what[96];
                    std::snprintf(what, sizeof what, "%s shape %d [%s] fpscr %x", OpName(op), shape, var.name,
                                  s.fpscr);
                    ++runs;
                    if (!RunBoth(f, off, s, what)) ++failures;
                }
            }
        }
    }
    std::printf("  %" PRIu64 " runs\n", runs);
    CHECK_EQ(failures, 0);
}

// ---------------------------------------------------------------------------------------------------------------
// memory

namespace {

void SetPolicies(int config) {
    for (GuestMemory* m : {w->mem.get(), w->ref.get()}) {
        m->ClearPolicy(kMem, kMemBytes, layout::kPolicySlow | layout::kPolicyCode);
        if (config == 1) m->SetPolicy(kMem, 0x1000, layout::kPolicySlow);
        if (config == 2) m->SetPolicy(kMem + 0x1000, 0x1000, layout::kPolicySlow);
        if (config == 3) m->SetPolicy(kMem, kMemBytes, layout::kPolicyCode);
    }
}

std::vector<uint32_t> TestAddresses() {
    std::vector<uint32_t> v;
    for (uint32_t base : {kMem, kMem + 0x02000000u, kMem ^ 0x40000000u, kMem & 0x3FFFFFFFu, kMem + 0x06000000u})
        for (uint32_t off : {0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 60u, 61u, 62u, 63u, 64u, 65u, 0xFF9u, 0xFFAu, 0xFFBu,
                             0xFFCu, 0xFFDu, 0xFFEu, 0xFFFu, 0x1000u, 0x1FF8u, 0x103Du})
            v.push_back(base + off);
    return v;
}

}  // namespace

TEST(A64MemoryOps) {
    GetWorld();
    int failures = 0;
    uint64_t runs = 0;
    Rng rng(poyo_test::Seed() ^ 0x4004);
    const std::vector<uint32_t> addrs = TestAddresses();
    const Type I = Type::I32, L = Type::I64, N = Type::None;
    struct M {
        Op op;
        Type result;
        Type value;
    };
    const M ops[] = {{Op::Load8, I, N},     {Op::Load16, I, N},    {Op::Load16S, I, N},   {Op::Load32, I, N},
                     {Op::Load64, L, N},    {Op::LoadRev16, I, N}, {Op::LoadRev32, I, N}, {Op::Store8, N, I},
                     {Op::Store16, N, I},   {Op::Store32, N, I},   {Op::Store64, N, L},   {Op::StoreRev16, N, I},
                     {Op::StoreRev32, N, I}, {Op::Dcbz, N, N},     {Op::Icbi, N, N},      {Op::DcbFlush, N, N}};
    for (int config = 0; config < 4; ++config) {
        SetPolicies(config);
        for (const M& m : ops) {
            OneOp o{m.op, m.result, {I, m.value, N}};
            std::vector<std::array<uint64_t, 6>> cases;
            for (uint32_t a : addrs) cases.push_back({a, 0, rng.Next(), 0, 0, 0});
            const Function f = BuildOneOp(o);
            for (const Variant& var : Variants()) {
                Allocation alloc;
                const uint32_t off = CompileWith(*var.be, f, var.target, alloc);
                if (off == ExecMemory::kNoSpace) {
                    ++failures;
                    continue;
                }
                for (const auto& c : cases) {
                    State s;
                    BaseState(s, rng);
                    SetOperand(s, I, 0, c[0], 0);
                    if (m.value != N) SetOperand(s, m.value, 1, c[2], 0);
                    char what[96];
                    std::snprintf(what, sizeof what, "%s [%s] policy %d addr %08x", OpName(m.op), var.name, config,
                                  static_cast<uint32_t>(c[0]));
                    ++runs;
                    if (!RunBoth(f, off, s, what, &rng)) ++failures;
                    if (failures > 10) break;
                }
            }
        }
    }
    SetPolicies(0);
    std::printf("  %" PRIu64 " runs\n", runs);
    CHECK_EQ(failures, 0);
}

TEST(A64StoreAtWindowEnd) {
    // A store crossing the window's end wraps (last < first): the slow path, even with a zero policy byte on the
    // last page (forced here: real non-RAM pages always have kPolicySlow).
    GetWorld();
    Rng rng(5);
    uint8_t* policy[2] = {w->mem->PolicyMap() + 0x3FFFF, w->ref->PolicyMap() + 0x3FFFF};
    const uint8_t saved = *policy[0];
    for (int config = 0; config < 2; ++config) {
        *policy[0] = *policy[1] = config ? 0 : saved;
        for (Op op : {Op::Store16, Op::Store32, Op::Store64}) {
            OneOp o{op, Type::None, {Type::I32, op == Op::Store64 ? Type::I64 : Type::I32, Type::None}};
            const Function f = BuildOneOp(o);
            Allocation alloc;
            const uint32_t off = CompileWith(*w->be, f, w->be->Target(), alloc);
            REQUIRE(off != ExecMemory::kNoSpace);
            const uint32_t size = op == Op::Store16 ? 2 : op == Op::Store32 ? 4 : 8;
            std::vector<uint32_t> addrs;
            for (uint32_t k = 1; k < size; ++k) addrs.push_back(0xC0000000u - k);  // wraps
            addrs.push_back(0x40000000u - size + 1);  // the physical view: wraps too
            if (config == 0) {  // real non-RAM policy: every store there is slow
                addrs.push_back(0xBFFFF000u);
                addrs.push_back(0xBFFFEFFEu);
            }
            for (uint32_t a : addrs) {
                if (config == 1 && ((a & layout::kWindowMask) + size - 1) <= layout::kWindowMask) continue;
                State s;
                BaseState(s, rng);
                s.gpr[3] = a;
                s.gpr[4] = 0xA1B2C3D4u;
                s.cr[1] = 0x1122334455667788ll;
                RunBoth(f, off, s, OpName(op), &rng);
                CHECK_MSG(g.slowStores == 1, "%s at %08x: %u slow stores", OpName(op), a, g.slowStores);
            }
        }
    }
    *policy[0] = *policy[1] = saved;
}

// Grouped stores (ir.h StoreGuard / GStore*): bases aligned, unaligned, crossing blocks and pages, mirrored, in the
// other views and wrapping at the window's end, every policy configuration, every variant; slow-path stores reach
// the Bus in the reference's order with the same bytes (a failed guard sends every member to the complete store).
namespace {

struct LoggedStore {
    uint32_t address, size;
    uint8_t first;
};
std::vector<LoggedStore> g_storeLog[2];  // native, reference

void LoggingSlowStore(void* user, uint32_t address, const uint8_t* bytes, uint32_t size) noexcept {
    g_storeLog[user == w->mem.get() ? 0 : 1].push_back({address, size, bytes[0]});
    CountingSlowStore(user, address, bytes, size);
}

}  // namespace

TEST(A64GroupedStores) {
    GetWorld();
    w->bus.slowStore = w->refBus.slowStore = &LoggingSlowStore;
    int failures = 0;
    uint64_t runs = 0;
    Rng rng(poyo_test::Seed() ^ 0x6006);
    const uint32_t bases[] = {kMem + 0x100,       kMem + 0x101,       kMem + 0x102, kMem + 0x103, kMem + 0x13E,
                              kMem + 0xF00,       kMem + 0xFF0,       kMem + 0xFFD, kMem + 0xFFE, kMem + 0x40,
                              kMem + 0x02000F80u, kMem & 0x3FFFFFFFu, (kMem & 0x3FFFFFFFu) | 0xC0000000u,
                              0xFFFFFFF0u,        0xFFFFFFFCu,        0x3FFFFFF8u,  0xBFFFFF00u};
    for (int shape = 0; shape < poyo_test_ir::kGroupedStoreShapes && failures == 0; ++shape) {
        const Function f = poyo_test_ir::GroupedStoreFunction(shape);
        for (const Variant& var : Variants()) {
            Allocation alloc;
            const uint32_t off = CompileWith(*var.be, f, var.target, alloc);
            if (off == ExecMemory::kNoSpace) {
                ++failures;
                continue;
            }
            for (int config = 0; config < 4 && failures == 0; ++config) {
                SetPolicies(config);
                for (uint32_t base : bases) {
                    State s;
                    BaseState(s, rng);
                    s.gpr[3] = base;
                    s.gpr[4] = kMem + 0x800 + (base & 3);
                    g_storeLog[0].clear();
                    g_storeLog[1].clear();
                    char what[96];
                    std::snprintf(what, sizeof what, "shape %d [%s] policy %d base %08x", shape, var.name, config, base);
                    ++runs;
                    bool ok = RunBoth(f, off, s, what, &rng);
                    bool same = g_storeLog[0].size() == g_storeLog[1].size();
                    for (size_t k = 0; same && k < g_storeLog[0].size(); ++k)
                        same = g_storeLog[0][k].address == g_storeLog[1][k].address &&
                               g_storeLog[0][k].size == g_storeLog[1][k].size &&
                               g_storeLog[0][k].first == g_storeLog[1][k].first;
                    CHECK_MSG(same, "%s: slow-store logs differ", what);
                    if (!ok || !same) {
                        ++failures;
                        break;
                    }
                }
            }
        }
    }
    SetPolicies(0);
    w->bus.slowStore = w->refBus.slowStore = &CountingSlowStore;
    std::printf("  %" PRIu64 " runs\n", runs);
    CHECK_EQ(failures, 0);
}

TEST(A64QuantizedAndHelpers) {
    GetWorld();
    int failures = 0;
    uint64_t runs = 0;
    Rng rng(poyo_test::Seed() ^ 0x5005);
    const Type I = Type::I32, P = Type::V128, N = Type::None;
    const uint32_t types[] = {0, 4, 5, 6, 7, 1};
    std::vector<std::array<uint64_t, 6>> cases;
    const std::vector<uint64_t> fv = F64Values();
    for (int i = 0; i < 400; ++i) {
        const uint32_t addr = kMem + (rng.Below(kMemBytes - 8));
        const uint32_t t = types[rng.Below(6)], sc = rng.Below(64);
        const uint32_t gqr = (t << 16) | (sc << 24) | t | (sc << 8);
        cases.push_back({addr, 0, fv[rng.Below(static_cast<uint32_t>(fv.size()))], RandomF64(rng), gqr, 0});
    }
    for (bool wbit : {false, true}) {
        // PsqLoad(addr, gqr): operand order a = addr (r3), b = gqr (r4)
        {
            OneOp o{Op::PsqLoad, P, {I, I, N}, wbit ? 1u : 0u};
            std::vector<std::array<uint64_t, 6>> c2;
            for (const auto& c : cases) c2.push_back({c[0], 0, c[4], 0, 0, 0});
            runs += RunOneOp(o, c2, {0, 3, 4}, 41, &failures);
        }
        // PsqStore(addr, value, gqr)
        {
            OneOp o{Op::PsqStore, N, {I, P, I}, wbit ? 1u : 0u};
            runs += RunOneOp(o, cases, {0, 1, 4, 6}, 42, &failures);
        }
        for (uint32_t t : {0u, 4u, 5u, 6u, 7u}) {
            for (uint32_t sc : {0u, 1u, 31u, 33u, 63u}) {
                const uint64_t imm = (wbit ? 1u : 0u) | (t << 1) | (sc << 4);
                runs += RunOneOp(OneOp{Op::PsqLoadK, P, {I, N, N}, imm}, cases, {0}, 43, &failures);
                runs += RunOneOp(OneOp{Op::PsqStoreK, N, {I, P, N}, imm}, cases, {0, 5}, 44, &failures);
            }
        }
    }
    // helpers: MfSpr / MtSpr / MfTbl / MfTbu (fixed time base)
    {
        std::vector<std::array<uint64_t, 6>> c;
        for (uint32_t x : kI32) c.push_back({x, 0, 0, 0, 0, 0});
        for (uint32_t n : {272u, 273u, 1008u}) {
            runs += RunOneOp(OneOp{Op::CallHelper, I, {N, N, N}, static_cast<uint64_t>(HelperId::MfSpr) | (uint64_t{n} << 32)},
                             c, {0}, 45, &failures);
            runs += RunOneOp(OneOp{Op::CallHelper, N, {I, N, N}, static_cast<uint64_t>(HelperId::MtSpr) | (uint64_t{n} << 32)},
                             c, {0}, 46, &failures);
        }
        runs += RunOneOp(OneOp{Op::CallHelper, I, {N, N, N}, static_cast<uint64_t>(HelperId::MfTbl)}, c, {0}, 47, &failures);
        runs += RunOneOp(OneOp{Op::CallHelper, I, {N, N, N}, static_cast<uint64_t>(HelperId::MfTbu)}, c, {0}, 47, &failures);
    }
    std::printf("  %" PRIu64 " runs\n", runs);
    CHECK_EQ(failures, 0);
}

// Native quantized loads / stores (a64_compile.cpp "quantized memory", a64_psq_stubs.cpp) against the IR interpreter
// (isa::PsqLoadValue / PsqStoreValue): every type (illegal ones too) x every scale x W, known GQR (PsqLoadK /
// PsqStoreK) and run-time GQR (PsqLoad / PsqStore: inline float path and the stubs), register values on each
// (type, scale)'s boundaries plus specials (tiny singles under NI: the thunk path), every rounding mode with NI off
// and on, aligned / misaligned / slow-path stores, operands in registers, spilled and with far branches.
TEST(A64PsqNativeExhaustive) {
    GetWorld();
    int failures = 0;
    uint64_t runs = 0;
    Rng rng(poyo_test::Seed() ^ 0x5051);
    const char* env = std::getenv("POYO_A64_PSQ_RUNS");
    const uint32_t perFn = env && std::atoi(env) > 0 ? static_cast<uint32_t>(std::atoi(env)) : 3u;
    for (int form = 0; form < 4 && failures <= 10; ++form) {
        const bool load = form < 2, known = (form & 1) != 0;
        for (uint32_t wb = 0; wb < 2; ++wb) {
            for (uint32_t type = 0; type < 8; ++type) {
                for (uint32_t scale = 0; scale < 64 && failures <= 10; ++scale) {
                    Builder b(0x80003000u);
                    b.NoteCode(0x80003000u);
                    const ValueId addr = b.Get(GprReg(3));
                    if (load) {
                        b.Set(FprReg(4), known ? b.PsqLoadK(addr, wb, type, scale) : b.PsqLoad(addr, b.Get(Reg::Gqr0), wb));
                    } else if (known) {
                        b.PsqStoreK(addr, b.Get(FprReg(1)), wb, type, scale);
                    } else {
                        b.PsqStore(addr, b.Get(FprReg(1)), b.Get(Reg::Gqr0), wb);
                    }
                    b.Exit(kExitPc);
                    const Function f = b.Finish();
                    for (const Variant& var : Variants()) {
                        Allocation alloc;
                        const uint32_t off = CompileWith(*var.be, f, var.target, alloc);
                        if (off == ExecMemory::kNoSpace) {
                            ++failures;
                            continue;
                        }
                        for (uint32_t run = 0; run < perFn; ++run) {
                            State s;
                            BaseState(s, rng);
                            s.fpscr = rng.Below(8);
                            const uint32_t a = kMem + (rng.Chance(25) ? 8 * rng.Below(0x3F0) : rng.Below(kMemBytes - 8));
                            s.gpr[3] = a;
                            const uint32_t half = type | (scale << 8);
                            const uint32_t other = static_cast<uint32_t>(rng.Next()) & 0x3F07u;
                            s.gqr[0] = load ? (half << 16) | other : half | (other << 16);
                            s.fpr[1].ps0 = psq_test::StoreValue(rng, scale);
                            s.fpr[1].ps1 = psq_test::StoreValue(rng, scale);
                            SetMemory(rng);
                            uint8_t words[8];
                            for (int k = 0; k < 2; ++k) {
                                const uint32_t wd = psq_test::LoadWord(rng);
                                for (int i = 0; i < 4; ++i) words[4 * k + i] = static_cast<uint8_t>(wd >> (24 - 8 * i));
                            }
                            w->mem->Write(a, words, 8);
                            w->ref->Write(a, words, 8);
                            const bool slow = !load && rng.Chance(20);
                            if (slow) SetPolicies(3);
                            char what[160];
                            std::snprintf(what, sizeof what,
                                          "%s%s w %u type %u scale %u [%s] fpscr %u addr %08x ps %016" PRIx64 " %016" PRIx64
                                          "%s",
                                          load ? "load" : "store", known ? "K" : "", wb, type, scale, var.name, s.fpscr, a,
                                          s.fpr[1].ps0, s.fpr[1].ps1, slow ? " (slow)" : "");
                            ++runs;
                            const bool same = RunBoth(f, off, s, what);
                            if (slow) SetPolicies(0);
                            if (!same && ++failures > 10) break;
                        }
                    }
                }
            }
        }
    }
    std::printf("  %" PRIu64 " runs\n", runs);
    CHECK_EQ(failures, 0);
}

TEST(A64SyncFpEnv) {
    // SyncFpEnv(r3) then an FP op that depends on the mode: the new FPSCR's rounding mode and NI apply.
    GetWorld();
    Builder b(0x80003000u);
    b.NoteCode(0x80003000u);
    b.SyncFpEnv(b.Get(GprReg(3)));
    const ValueId x = b.Ps0(b.Get(FprReg(1))), y = b.Ps0(b.Get(FprReg(2)));
    b.Set(FprReg(10), b.MakePair(b.FAdd(x, y), b.FMul(x, y)));
    b.Set(FprReg(11), b.MakePair(b.FDivS(x, y), b.FMadd(x, y, x)));
    b.Exit(kExitPc);
    const Function f = b.Finish();
    Allocation alloc;
    const uint32_t off = CompileWith(*w->be, f, w->be->Target(), alloc);
    REQUIRE(off != ExecMemory::kNoSpace);
    Rng rng(77);
    const std::vector<uint64_t> fv = F64Values();
    for (int i = 0; i < 3000; ++i) {
        State s;
        BaseState(s, rng);
        s.fpscr = rng.Below(8);
        s.gpr[3] = rng.Below(8);
        s.fpr[1].ps0 = rng.Chance(50) ? fv[rng.Below(static_cast<uint32_t>(fv.size()))] : RandomF64(rng);
        s.fpr[2].ps0 = rng.Chance(50) ? fv[rng.Below(static_cast<uint32_t>(fv.size()))] : RandomF64(rng);
        if (!RunBoth(f, off, s, "SyncFpEnv")) break;
    }
}

// ---------------------------------------------------------------------------------------------------------------
// transfers: calls between compiled regions, frames, mismatches, the depth guard, stale continuations, hooks, exits

namespace {

constexpr uint32_t kCallee = 0x80007000u;
constexpr uint32_t kRet = 0x80003008u;

// r3 += 1; return to `ret` (LR when ret == 0).
Function Callee(uint32_t ret) {
    Builder b(kCallee);
    b.NoteCode(kCallee);
    b.Set(GprReg(3), b.Add(b.Get(GprReg(3)), b.ConstI32(1)));
    b.Return(ret ? b.ConstI32(ret) : b.Get(Reg::Lr));
    return b.Finish();
}

// lr = kRet; call `target`; then r4 = r3 * 2 + r6; exit.
Function Caller(uint32_t target) {
    Builder b(0x80003000u);
    b.NoteCode(0x80003000u);
    b.Set(GprReg(6), b.Xor(b.Get(GprReg(6)), b.ConstI32(0x5555)));
    b.Set(Reg::Lr, b.ConstI32(kRet));
    const BlockId cont = b.Call(target, kRet);
    b.SetInsertBlock(cont);
    b.Set(GprReg(4), b.Add(b.Mul(b.Get(GprReg(3)), b.ConstI32(2)), b.Get(GprReg(6))));
    b.Exit(kExitPc);
    return b.Finish();
}

uint32_t Compile(const Function& f) {
    Allocation a;
    return CompileWith(*w->be, f, w->be->Target(), a);
}

void Expect(std::initializer_list<Event> events) {
    g.events.assign(events.begin(), events.end());
    g.next = 0;
    g.error.clear();
    g.lookups = g.hooks = 0;
}

uint32_t HookClearValidity(State* s, uint32_t pc) noexcept {
    poyo_test_ir::FakeCallee(*s, pc);
    *w->exec->Data(w->validity) = 0;
    return 0;
}
uint32_t HookLeaves(State*, uint32_t) noexcept { return w->stubs.exitStub; }  // leave with kStatusStop
uint32_t g_hookTarget = 0;
uint32_t HookContinues(State* s, uint32_t) noexcept {  // continue at code (ContinueAt / RunOriginal)
    s->pc = kCallee;
    return g_hookTarget;
}
// Points the topmost frame's host return at the stale-return stub (as a reclamation does), then returns like blr.
uint32_t HookStales(State* s, uint32_t) noexcept {
    const uintptr_t sp = static_cast<uintptr_t>(s->scratch[abi::kSlotFrameSp]);
    const uintptr_t stale = reinterpret_cast<uintptr_t>(w->exec->codeBase()) + w->stubs.staleReturnStub;
    std::memcpy(reinterpret_cast<void*>(sp + abi::kFrameHostReturnA64), &stale, 8);
    s->gpr[9] = 0x57A1E;
    return 0;
}
uint32_t HookToSentinel(State* s, uint32_t) noexcept {
    s->lr = abi::kSentinelPc;
    return 0;
}
uint32_t HookSetLr(State* s, uint32_t) noexcept {
    s->gpr[9] = 0x99;
    return 0;
}

}  // namespace

TEST(A64CallsAndReturns) {
    GetWorld();
    Rng rng(9);
    const uint32_t caller = Compile(Caller(kCallee));
    const uint32_t callee = Compile(Callee(0));
    const uint32_t calleeBad = Compile(Callee(0x80009000u));
    REQUIRE(caller != ExecMemory::kNoSpace && callee != ExecMemory::kNoSpace && calleeBad != ExecMemory::kNoSpace);
    State s0;
    BaseState(s0, rng);

    {  // compiled callee through the host return stack: one lookup for the callee, one for the exit
        g.map[kCallee] = callee;
        Expect({{Event::Final, kExitPc}});
        State s = s0;
        CHECK_EQ(Enter(s, caller), abi::kStatusStop);
        CHECK(g.error.empty());
        CHECK_EQ(s.gpr[3], s0.gpr[3] + 1);
        CHECK_EQ(s.gpr[4], (s0.gpr[3] + 1) * 2 + (s0.gpr[6] ^ 0x5555u));
        CHECK_EQ(s.lr, kRet);
        CHECK_EQ(s.pc, kExitPc);
        CHECK_EQ(g.lookups, 2u);
        // with the callee in the dispatch table: no lookup for it
        PublishOffset(w->mem->DispatchEntry(kCallee), callee);
        Expect({{Event::Final, kExitPc}});
        s = s0;
        CHECK_EQ(Enter(s, caller), abi::kStatusStop);
        CHECK_EQ(g.lookups, 1u);
        CHECK_EQ(s.gpr[4], (s0.gpr[3] + 1) * 2 + (s0.gpr[6] ^ 0x5555u));
        PublishOffset(w->mem->DispatchEntry(kCallee), 0);
        g.map.clear();
    }
    {  // the callee returns elsewhere: mismatch, dispatch(LR); the continuation does not run
        g.map[kCallee] = calleeBad;
        Expect({{Event::Final, 0x80009000u}});
        State s = s0;
        CHECK_EQ(Enter(s, caller), abi::kStatusStop);
        CHECK(g.error.empty());
        CHECK_EQ(s.gpr[3], s0.gpr[3] + 1);
        CHECK_EQ(s.gpr[4], s0.gpr[4]);
        CHECK_EQ(s.pc, 0x80009000u);
        g.map.clear();
    }
    {  // hook callee that invalidates the caller: the continuation dispatches to the return pc instead
        g.hook = &HookClearValidity;
        Expect({{Event::Call, kCallee}, {Event::Final, kRet}});
        State s = s0;
        State e = s0;  // what the callee leaves; the continuation must not run after it
        poyo_test_ir::FakeCallee(e, kCallee);
        CHECK_EQ(Enter(s, caller), abi::kStatusStop);
        CHECK(g.error.empty());
        CHECK_EQ(s.gpr[3], e.gpr[3]);
        CHECK_EQ(s.gpr[4], e.gpr[4]);
        CHECK_EQ(s.pc, kRet);
        *w->exec->Data(w->validity) = 1;
        g.hook = nullptr;
    }
    {  // hook asking to leave (continue at the exit stub)
        g.hook = &HookLeaves;
        Expect({{Event::Call, kCallee}});
        State s = s0;
        CHECK_EQ(Enter(s, caller), abi::kStatusStop);
        g.hook = nullptr;
    }
    {  // hook continuing at code: the callee runs in the call's frame, its return reaches the continuation
        g_hookTarget = callee;
        g.hook = &HookContinues;
        Expect({{Event::Call, kCallee}, {Event::Final, kExitPc}});
        State s = s0;
        CHECK_EQ(Enter(s, caller), abi::kStatusStop);
        CHECK(g.error.empty());
        CHECK_EQ(s.pc, kExitPc);
        CHECK_EQ(s.gpr[3], s0.gpr[3] + 1);
        CHECK_EQ(s.gpr[4], (s0.gpr[3] + 1) * 2 + (s0.gpr[6] ^ 0x5555u));
        g.hook = nullptr;
    }
    {  // a host-return slot rewritten at the boundary: the return dispatches the return pc, no continuation
        g.hook = &HookStales;
        Expect({{Event::Call, kCallee}, {Event::Final, kRet}});
        State s = s0;
        CHECK_EQ(Enter(s, caller), abi::kStatusStop);
        CHECK(g.error.empty());
        CHECK_EQ(s.pc, kRet);
        CHECK_EQ(s.gpr[9], 0x57A1Eu);
        CHECK_EQ(s.gpr[4], s0.gpr[4]);
        g.hook = nullptr;
    }
    {  // hook returning normally (LR == the pushed return pc): the continuation runs
        g.hook = &HookSetLr;
        Expect({{Event::Call, kCallee}, {Event::Final, kExitPc}});
        State s = s0;
        CHECK_EQ(Enter(s, caller), abi::kStatusStop);
        CHECK(g.error.empty());
        CHECK_EQ(s.gpr[9], 0x99u);
        CHECK_EQ(s.gpr[4], s0.gpr[3] * 2 + (s0.gpr[6] ^ 0x5555u));
        g.hook = nullptr;
    }
    {  // depth guard: every call resets the host stack; the callee's return then mismatches against the sentinel
        g.hook = &HookSetLr;
        Expect({{Event::Call, kCallee}, {Event::Final, kRet}});
        State s = s0;
        s.scratch[abi::kSlotStackLimit] = ~uint64_t{0};
        CHECK_EQ(Enter(s, caller), abi::kStatusStop);
        CHECK(g.error.empty());
        CHECK_EQ(s.pc, kRet);
        CHECK_EQ(s.gpr[4], s0.gpr[4]);
        // ... and a callee returning to the sentinel after the reset ends the run as a completed call
        g.hook = &HookToSentinel;
        Expect({{Event::Call, kCallee}});
        s = s0;
        s.scratch[abi::kSlotStackLimit] = ~uint64_t{0};
        CHECK_EQ(Enter(s, caller), abi::kStatusReturned);
        g.hook = nullptr;
    }
    {  // a region returning to the trampoline's sentinel frame; an exit to the sentinel pc (its table entry)
        Builder b(0x80003100u);
        b.NoteCode(0x80003100u);
        b.Set(GprReg(7), b.ConstI32(1234));
        b.Return(b.ConstI32(abi::kSentinelPc));
        const uint32_t r = Compile(b.Finish());
        Expect({});
        State s = s0;
        CHECK_EQ(Enter(s, r), abi::kStatusReturned);
        CHECK_EQ(s.gpr[7], 1234u);
        Builder c(0x80003200u);
        c.NoteCode(0x80003200u);
        c.ExitIndirect(c.ConstI32(abi::kSentinelPc));
        const uint32_t r2 = Compile(c.Finish());
        Expect({});
        s = s0;
        CHECK_EQ(Enter(s, r2), abi::kStatusReturned);
        CHECK_EQ(g.lookups, 0u);
    }
    {  // host exit and an interpreter exit
        Builder b(0x80003300u);
        b.NoteCode(0x80003300u);
        b.Set(GprReg(7), b.ConstI32(77));
        b.HostExit(ExitReason::Trap, 0x80003310u);
        const uint32_t r = Compile(b.Finish());
        Expect({});
        State s = s0;
        CHECK_EQ(Enter(s, r), abi::kStatusHostExit);
        CHECK_EQ(s.scratch[abi::kSlotExitReason], static_cast<uint64_t>(ExitReason::Trap));
        CHECK_EQ(s.pc, 0x80003310u);
        CHECK_EQ(s.gpr[7], 77u);
        Builder c(0x80003400u);
        c.NoteCode(0x80003400u);
        c.Set(GprReg(7), c.Add(c.Get(GprReg(7)), c.ConstI32(1)));
        c.Interp(0x80003404u, 0xDEAD0001u);  // RefInterp: leaves with Syscall
        c.Set(GprReg(8), c.ConstI32(5));
        c.Exit(kExitPc);
        const Function fc = c.Finish();
        const uint32_t r2 = Compile(fc);
        State a = s0, bb = s0;
        RunBoth(fc, r2, a, "interp exit");
        Expect({});
        CHECK_EQ(Enter(a, r2), abi::kStatusHostExit);
        CHECK_EQ(a.scratch[abi::kSlotExitReason], static_cast<uint64_t>(ExitReason::Syscall));
        CHECK_EQ(a.pc, 0x80003408u);
        CHECK_EQ(a.gpr[8], s0.gpr[8]);
        (void)bb;
    }
}

TEST(A64PressureAcrossCalls) {
    // Many values live across thunk calls (FP thunks, a slow store, a native-FP slow path) in caller-saved registers.
    GetWorld();
    Builder b(0x80003000u);
    b.NoteCode(0x80003000u);
    std::vector<ValueId> ints, vecs;
    for (uint32_t i = 3; i < 29; ++i) ints.push_back(b.Get(GprReg(i)));
    for (uint32_t i = 1; i < 24; ++i) vecs.push_back(b.Get(FprReg(i)));
    const ValueId x = b.Ps0(vecs[0]), y = b.Ps1(vecs[1]);
    const ValueId m = b.FMadd(x, y, b.Ps0(vecs[2]));                              // thunk
    const ValueId q = b.FAdd(x, b.ConstF64Bits(0x7FF8000000000001ull));          // native, NaN: slow path
    b.Store32(b.Add(b.And(ints[0], b.ConstI32(0xFFC)), b.ConstI32(kMem)), ints[1]);  // maybe slow
    const ValueId pr = b.Ps(Op::PsMadd, vecs[3], vecs[4], vecs[5]);              // pair thunk
    const ValueId d2s = b.DoubleToSingle(m);
    for (size_t i = 0; i < ints.size(); ++i) b.Set(GprReg(3 + static_cast<uint32_t>(i)), b.Add(ints[i], d2s));
    for (size_t i = 0; i < vecs.size(); ++i)
        b.Set(FprReg(1 + static_cast<uint32_t>(i)), i == 6 ? pr : b.InsertPs0(vecs[i], i & 1 ? q : m));
    b.Exit(kExitPc);
    const Function f = b.Finish();
    Rng rng(321);
    for (int config : {0, 1}) {
        SetPolicies(config);
        for (const Variant& var : Variants()) {
            Allocation alloc;
            const uint32_t off = CompileWith(*var.be, f, var.target, alloc);
            REQUIRE(off != ExecMemory::kNoSpace);
            for (int i = 0; i < 30; ++i) {
                State s;
                BaseState(s, rng);
                for (Fpr& fp : s.fpr) {
                    fp.ps0 = RandomF64(rng);
                    fp.ps1 = RandomF64(rng);
                }
                RunBoth(f, off, s, var.name, &rng);
            }
        }
    }
    SetPolicies(0);
}

// ---------------------------------------------------------------------------------------------------------------
// random functions

namespace {

// A wider random generator than ir_test_support's: every op the backend implements, operands from earlier values
// of the block, registers and constants, diamonds and loops, all exits.
struct Soup {
    Rng& rng;
    Builder b{0x80003000u};
    uint32_t pc = 0x80003000u;
    std::vector<ValueId> pool[5];  // by Type
    const std::vector<uint64_t>& fv;

    Soup(Rng& r, const std::vector<uint64_t>& f) : rng(r), fv(f) {}
    void Note() {
        b.NoteCode(pc);
        pc += 4;
    }
    void Enter(BlockId blk) {
        b.SetInsertBlock(blk);
        for (auto& p : pool) p.clear();
    }
    ValueId Keep(ValueId v) {
        if (v != kNoValue && b.TypeOf(v) != Type::None) pool[static_cast<int>(b.TypeOf(v))].push_back(v);
        return v;
    }
    ValueId Val(Type t) {
        auto& p = pool[static_cast<int>(t)];
        const uint32_t k = rng.Below(10);
        if (k < 4 && !p.empty()) return p[rng.Below(static_cast<uint32_t>(p.size()))];
        if (k < 6) {
            switch (t) {
                case Type::I32: return Keep(b.ConstI32(rng.Chance(50) ? kI32[rng.Below(28)] : static_cast<uint32_t>(rng.Next())));
                case Type::I64: return Keep(b.ConstI64(static_cast<uint64_t>(isa::CrvFromNibble(rng.Below(16)))));
                case Type::F64: return Keep(b.ConstF64Bits(fv[rng.Below(static_cast<uint32_t>(fv.size()))]));
                default: break;
            }
        }
        switch (t) {
            case Type::I32: return b.Get(GprReg(3 + rng.Below(10)));
            case Type::I64: return b.Get(CrReg(rng.Below(8)));
            case Type::F64: return Keep(rng.Chance(50) ? b.Ps0(b.Get(FprReg(1 + rng.Below(6)))) : b.Ps1(b.Get(FprReg(1 + rng.Below(6)))));
            default: return b.Get(FprReg(1 + rng.Below(6)));
        }
    }
    ValueId Addr() {
        const ValueId off = Keep(b.And(Val(Type::I32), b.ConstI32(rng.Chance(70) ? 0x1FF8u : 0x1FF7u)));
        return Keep(b.Add(off, b.ConstI32(kMem)));
    }
    void Sink(ValueId v) {
        if (v == kNoValue) return;
        switch (b.TypeOf(v)) {
            case Type::I32: b.Set(GprReg(3 + rng.Below(10)), v); break;
            case Type::I64: b.Set(CrReg(rng.Below(8)), v); break;
            case Type::F64: {
                const Reg r = FprReg(1 + rng.Below(6));
                b.Set(r, b.InsertPs0(b.Get(r), v));
                break;
            }
            case Type::V128: b.Set(FprReg(1 + rng.Below(6)), v); break;
            default: break;
        }
    }
    void Op1() {
        Note();
        static const Op kI2[] = {Op::Add, Op::Sub, Op::Mul, Op::MulHS, Op::MulHU, Op::DivS, Op::DivU, Op::And,
                                 Op::Or, Op::Xor, Op::AndC, Op::OrC, Op::Nand, Op::Nor, Op::Eqv, Op::Shl, Op::Shr,
                                 Op::Sar, Op::Rotl, Op::CarryAdd, Op::OvAdd, Op::OvSub, Op::OvMul, Op::OvDivS,
                                 Op::OvDivU, Op::CarrySar};
        static const Op kI1[] = {Op::Cntlz, Op::Extsb, Op::Extsh, Op::Neg, Op::Not};
        static const Op kImm[] = {Op::ShlI, Op::ShrI, Op::SarI, Op::RotlI, Op::CarrySarI};
        static const Op kF2[] = {Op::FAdd, Op::FSub, Op::FMul, Op::FDiv, Op::FAddS, Op::FSubS, Op::FMulS, Op::FDivS};
        static const Op kF3[] = {Op::FMadd, Op::FMsub, Op::FNmadd, Op::FNmsub, Op::FMaddS, Op::FMsubS, Op::FNmaddS,
                                 Op::FNmsubS, Op::FSel};
        static const Op kF1[] = {Op::FNeg, Op::FAbs, Op::FNabs, Op::FRsp, Op::FRes, Op::FRsqrte, Op::FCtiw, Op::FCtiwz};
        static const Op kP2[] = {Op::PsAdd, Op::PsSub, Op::PsMul, Op::PsDiv, Op::PsMuls0, Op::PsMuls1, Op::PsMerge00,
                                 Op::PsMerge01, Op::PsMerge10, Op::PsMerge11};
        static const Op kP3[] = {Op::PsMadd, Op::PsMsub, Op::PsNmadd, Op::PsNmsub, Op::PsMadds0, Op::PsMadds1,
                                 Op::PsSum0, Op::PsSum1, Op::PsSel};
        static const Op kP1[] = {Op::PsRes, Op::PsRsqrte, Op::PsNeg, Op::PsAbs, Op::PsNabs};
        const Type I = Type::I32, L = Type::I64, F = Type::F64, P = Type::V128;
        switch (rng.Below(22)) {
            case 0: case 1: case 2:
                Sink(Keep(b.Emit(kI2[rng.Below(26)], I, Val(I), Val(I))));
                break;
            case 3: Sink(Keep(b.Emit(kI1[rng.Below(5)], I, Val(I)))); break;
            case 4: Sink(Keep(b.Emit(kImm[rng.Below(5)], I, Val(I), kNoValue, kNoValue, rng.Below(32)))); break;
            case 5: {
                static const Op k3[] = {Op::Adde, Op::CarryAdde, Op::OvAdde};
                Sink(Keep(b.Emit(k3[rng.Below(3)], I, Val(I), Val(I), rng.Chance(70) ? b.Get(Reg::XerCa) : Val(I))));
                break;
            }
            case 6: Sink(Keep(rng.Chance(50) ? b.CmpS(Val(I), Val(I)) : b.CmpU(Val(I), Val(I)))); break;
            case 7:
                switch (rng.Below(6)) {
                    case 0: Sink(Keep(b.CrBit(Val(L), rng.Below(4)))); break;
                    case 1: Sink(Keep(b.CrNibble(Val(L)))); break;
                    case 2: Sink(Keep(b.CrFromNibble(Val(I)))); break;
                    case 3: Sink(Keep(b.CrSetBit(Val(L), rng.Below(4), Val(I)))); break;
                    case 4: Sink(Keep(b.CrWithSo(Val(L), Val(I)))); break;
                    default: Sink(Keep(rng.Chance(50) ? b.Trunc(Val(L)) : b.ZExt(Val(I)))); break;
                }
                break;
            case 8: {
                static const Type kT[] = {Type::I32, Type::I64, Type::F64, Type::V128};
                const Type t = kT[rng.Below(4)];
                Sink(Keep(b.Select(Val(I), Val(t), Val(t))));
                break;
            }
            case 9: case 10: {
                const ValueId a = Addr();
                switch (rng.Below(14)) {
                    case 0: Sink(Keep(b.Load8(a))); break;
                    case 1: Sink(Keep(b.Load16(a))); break;
                    case 2: Sink(Keep(b.Load16S(a))); break;
                    case 3: Sink(Keep(b.Load32(a))); break;
                    case 4: Sink(Keep(b.Load64(a))); break;
                    case 5: Sink(Keep(b.LoadRev16(a))); break;
                    case 6: Sink(Keep(b.LoadRev32(a))); break;
                    case 7: b.Store8(a, Val(I)); break;
                    case 8: b.Store16(a, Val(I)); break;
                    case 9: b.Store32(a, Val(I)); break;
                    case 10: b.Store64(a, Val(L)); break;
                    case 11: b.StoreRev16(a, Val(I)); break;
                    case 12: b.StoreRev32(a, Val(I)); break;
                    default: b.Dcbz(a); break;
                }
                break;
            }
            case 11: Sink(Keep(b.Emit(kF2[rng.Below(8)], F, Val(F), Val(F)))); break;
            case 12: Sink(Keep(b.Emit(kF3[rng.Below(9)], F, Val(F), Val(F), Val(F)))); break;
            case 13: Sink(Keep(b.Emit(kF1[rng.Below(8)], F, Val(F)))); break;
            case 14: Sink(Keep(b.Ps(kP2[rng.Below(10)], Val(P), Val(P)))); break;
            case 15: Sink(Keep(b.Ps(kP3[rng.Below(9)], Val(P), Val(P), Val(P)))); break;
            case 16: Sink(Keep(b.Ps(kP1[rng.Below(5)], Val(P)))); break;
            case 17:
                switch (rng.Below(4)) {
                    case 0: Sink(Keep(b.CmpF(Val(F), Val(F)))); break;
                    case 1: Sink(Keep(b.Ps(rng.Chance(50) ? Op::PsCmp0 : Op::PsCmp1, Val(P), Val(P)))); break;
                    case 2: Sink(Keep(b.F64ToBits(Val(F)))); break;
                    default: Sink(Keep(b.BitsToF64(Val(L)))); break;
                }
                break;
            case 18:
                switch (rng.Below(4)) {
                    case 0: Sink(Keep(b.MakePair(Val(F), Val(F)))); break;
                    case 1: Sink(Keep(b.Dup(Val(F)))); break;
                    case 2: Sink(Keep(b.InsertPs0(Val(P), Val(F)))); break;
                    default: Sink(Keep(b.Ps1(Val(P)))); break;
                }
                break;
            case 19:
                if (rng.Chance(50))
                    Sink(Keep(b.SingleToDouble(Val(I))));
                else
                    Sink(Keep(b.DoubleToSingle(Val(F))));
                break;
            case 20: {
                static const uint32_t kTypes[] = {0, 4, 5, 6, 7};
                const bool wb = rng.Chance(30);
                const uint32_t t = kTypes[rng.Below(5)], sc = rng.Below(64);
                if (rng.Chance(50))
                    Sink(Keep(b.PsqLoadK(Addr(), wb, t, sc)));
                else
                    b.PsqStoreK(Addr(), Val(P), wb, t, sc);
                break;
            }
            default:
                switch (rng.Below(4)) {
                    case 0: Sink(Keep(b.CallHelper(HelperId::MfSpr, 272 + rng.Below(4)))); break;
                    case 1: b.CallHelper(HelperId::MtSpr, 272 + rng.Below(4), Val(I)); break;
                    case 2: b.SyncFpEnv(b.And(Val(I), b.ConstI32(7))); break;
                    default: b.Interp(pc - 4, static_cast<uint32_t>(rng.Next())); break;
                }
                break;
        }
    }
    ValueId Cond() {
        if (rng.Chance(60)) return b.CrBit(rng.Chance(50) ? b.CmpS(Val(Type::I32), Val(Type::I32)) : b.CmpU(Val(Type::I32), Val(Type::I32)), rng.Below(4));
        if (rng.Chance(50)) return b.CrBit(Val(Type::I64), rng.Below(4));
        return Val(Type::I32);
    }
    void Leave() {
        Note();
        switch (rng.Below(5)) {
            case 0: b.Return(b.Get(Reg::Lr)); break;
            case 1: b.ExitIndirect(b.And(Val(Type::I32), b.ConstI32(~3u))); break;
            case 2: b.HostExit(ExitReason::Syscall, pc); break;
            default: b.Exit(0x80005000u + 4 * rng.Below(16)); break;
        }
    }
    // Emits statements into the current block; false when it ended the block with an exit (only if mayExit).
    bool Seq(uint32_t depth, uint32_t loops, bool mayExit) {
        const uint32_t n = 1 + rng.Below(3);
        for (uint32_t i = 0; i < n; ++i) {
            const uint32_t k = rng.Below(10);
            if (k < 5 || depth >= 3) {
                const uint32_t ops = 1 + rng.Below(14);
                for (uint32_t j = 0; j < ops; ++j) Op1();
            } else if (k < 7) {
                const ValueId c = Cond();
                const BlockId t = b.NewBlock(pc), e = b.NewBlock(pc + 0x80), m = b.NewBlock(pc + 0x100);
                b.Branch(c, t, e);
                b.Seal(t);
                b.Seal(e);
                Enter(t);
                const bool openT = Seq(depth + 1, loops, mayExit);
                if (openT) b.Jump(m);
                Enter(e);
                if (Seq(depth + 1, loops, mayExit && openT)) b.Jump(m);
                b.Seal(m);
                Enter(m);
            } else if (k < 9 && loops < 2) {
                const Reg counter = loops == 0 ? Reg::Ctr : GprReg(30);
                b.Set(counter, b.ConstI32(1 + rng.Below(3)));
                const BlockId h = b.NewBlock(pc);
                b.Jump(h);
                Enter(h);
                Seq(depth + 1, loops + 1, false);
                Note();
                const ValueId c = b.Sub(b.Get(counter), b.ConstI32(1));
                b.Set(counter, c);
                const BlockId x = b.NewBlock(pc);
                b.Branch(b.CrBit(b.CmpU(c, b.ConstI32(0)), 2), x, h);
                b.Seal(h);
                b.Seal(x);
                Enter(x);
            } else if (mayExit && rng.Chance(25)) {
                Leave();
                return false;
            } else {
                Op1();
            }
        }
        return true;
    }
};

Function RandomSoup(Rng& rng, const std::vector<uint64_t>& fv) {
    Soup s(rng, fv);
    if (s.Seq(0, 0, true)) s.Leave();
    return s.b.Finish();
}

void FuzzState(State& s, Rng& rng, const std::vector<uint64_t>& fv) {
    BaseState(s, rng);
    for (Fpr& f : s.fpr) {
        f.ps0 = rng.Chance(40) ? fv[rng.Below(static_cast<uint32_t>(fv.size()))] : RandomF64(rng);
        f.ps1 = rng.Chance(40) ? fv[rng.Below(static_cast<uint32_t>(fv.size()))] : RandomF64(rng);
    }
    s.fpscr = rng.Below(8);
}

struct FuzzStats {
    uint64_t functions = 0, compiled = 0, runs = 0, skipped = 0;
};

void FuzzOne(Function f, Rng& rng, const std::vector<uint64_t>& fv, FuzzStats& st, int& failures, const char* what) {
    std::string err;
    if (!Verify(f, &err)) {
        CHECK_MSG(false, "%s: generated function does not verify: %s", what, err.c_str());
        ++failures;
        return;
    }
    ++st.functions;
    const uint32_t pipeline = rng.Below(4);
    if (pipeline & 1) RunDefaultPasses(f);
    if (pipeline & 2) SplitCriticalEdges(f);
    if (!Verify(f, &err)) return;
    const World& wd = GetWorld();
    const TargetRegs& full = wd.be->Target();
    const TargetRegs targets[] = {full, Restricted(full, {19, 20, 0, 1, 2}, {0, 1, 2}), Restricted(full, {0}, {0})};
    for (uint32_t t = 0; t < 3; ++t) {
        backend::Backend& be = t == 2 && rng.Chance(50) ? *wd.beFar : (rng.Chance(20) ? *wd.beNoFp : *wd.be);
        Allocation alloc;
        bool skipped = false;
        const uint32_t off = CompileWith(be, f, targets[t], alloc, &skipped);
        if (off == ExecMemory::kNoSpace) {
            if (skipped) ++st.skipped;
            else ++failures;
            continue;
        }
        ++st.compiled;
        for (int r = 0; r < 2; ++r) {
            SetPolicies(rng.Chance(25) ? 1 : 0);
            State s;
            FuzzState(s, rng, fv);
            ++st.runs;
            if (!RunBoth(f, off, s, what, &rng)) {
                ++failures;
                SetPolicies(0);
                return;
            }
        }
    }
    SetPolicies(0);
}

}  // namespace

TEST(A64FuzzGenerator) {
    GetWorld();
    const std::vector<uint64_t> fv = F64Values();
    Rng rng(poyo_test::Seed() ^ 0x6006);
    FuzzStats st;
    int failures = 0;
    for (int i = 0; i < 1500 && failures < 3; ++i) {
        poyo_test_ir::GenOptions opt;
        opt.maxDepth = 2 + rng.Below(3);
        opt.maxOpsPerBlock = 4 + rng.Below(14);
        FuzzOne(poyo_test_ir::RandomFunction(rng, opt), rng, fv, st, failures, "generator");
    }
    std::printf("  %" PRIu64 " functions, %" PRIu64 " compiled, %" PRIu64 " runs, %" PRIu64 " allocations skipped\n",
                st.functions, st.compiled, st.runs, st.skipped);
    CHECK_EQ(failures, 0);
}

TEST(A64FuzzSoup) {
    GetWorld();
    const std::vector<uint64_t> fv = F64Values();
    Rng rng(poyo_test::Seed() ^ 0x7007);
    FuzzStats st;
    int failures = 0;
    for (int i = 0; i < 1500 && failures < 3; ++i) FuzzOne(RandomSoup(rng, fv), rng, fv, st, failures, "soup");
    std::printf("  %" PRIu64 " functions, %" PRIu64 " compiled, %" PRIu64 " runs, %" PRIu64 " allocations skipped\n",
                st.functions, st.compiled, st.runs, st.skipped);
    CHECK_EQ(failures, 0);
}

TEST(A64FarBranchRetry) {
    // More than 1 MiB of code between a store's policy test and its cold slow path: the short conditional branch
    // cannot reach, Compile retries with long forms by itself.
    GetWorld();
    Builder b(0x80003000u);
    b.NoteCode(0x80003000u);
    b.Store32(b.Add(b.And(b.Get(GprReg(3)), b.ConstI32(0xFFC)), b.ConstI32(kMem)), b.Get(GprReg(4)));
    ValueId x = b.Get(GprReg(5));
    for (uint32_t i = 0; i < 280000; ++i) x = b.Xor(x, b.ConstI32(1u << (i & 31)));
    b.Set(GprReg(6), x);
    b.Exit(kExitPc);
    const Function f = b.Finish();
    Allocation alloc;
    ResetArenaIfFull();
    const uint32_t before = w->exec->codeUsed();
    const uint32_t off = CompileWith(*w->be, f, w->be->Target(), alloc);
    REQUIRE(off != ExecMemory::kNoSpace);
    CHECK(w->exec->codeUsed() - before > (1u << 20));
    Rng rng(4);
    for (int config : {0, 1}) {
        SetPolicies(config);
        State s;
        BaseState(s, rng);
        RunBoth(f, off, s, "far retry", &rng);
        CHECK_EQ(g.slowStores, config == 1 ? 1u : 0u);
    }
    SetPolicies(0);
}

// ir::Op::RegionValid (the checks around inlined calls): the validity byte, and for a poll also the region's own
// dispatch entry (RequestStop unpublishes every entry). Built without passes (ElideValidityChecks would fold a check
// at the region's entry), in every variant.
TEST(A64RegionValidChecks) {
    GetWorld();
    constexpr uint32_t kEntry = 0x80003000u;
    for (uint32_t poll = 0; poll < 2; ++poll) {
        Builder b(kEntry);
        b.NoteCode(kEntry);
        const BlockId ok = b.NewBlock(kEntry + 4), stale = b.NewBlock(kEntry + 8);
        b.Branch(b.Emit(Op::RegionValid, Type::I32, kNoValue, kNoValue, kNoValue, poll), ok, stale);
        b.Seal(ok);
        b.Seal(stale);
        b.SetInsertBlock(ok);
        b.Set(GprReg(3), b.ConstI32(1));
        b.Exit(kExitPc);
        b.SetInsertBlock(stale);
        b.Set(GprReg(3), b.ConstI32(2));
        b.Exit(kExitPc + 4);
        const Function f = b.Finish();
        for (const Variant& var : Variants()) {
            Allocation alloc;
            const uint32_t off = CompileWith(*var.be, f, var.target, alloc);
            REQUIRE(off != ExecMemory::kNoSpace);
            for (int valid = 0; valid < 2; ++valid)
                for (int published = 0; published < 2; ++published) {
                    const bool want = valid && (!poll || published);
                    PublishOffset(w->mem->DispatchEntry(kEntry), published ? off : 0);
                    *w->exec->Data(w->validity) = static_cast<uint8_t>(valid);
                    Expect({{Event::Final, want ? kExitPc : kExitPc + 4}});
                    State s{};
                    const uint32_t status = Enter(s, off);
                    CHECK_MSG(status == abi::kStatusStop && g.error.empty() && s.gpr[3] == (want ? 1u : 2u),
                              "[%s] poll %u valid %d published %d: status %u r3 %u %s", var.name, poll, valid,
                              published, status, s.gpr[3], g.error.c_str());
                }
        }
    }
    *w->exec->Data(w->validity) = 1;
    PublishOffset(w->mem->DispatchEntry(kEntry), 0);
}

TEST(A64Tier1OpsAndGroupedLoads) {
    GetWorld();
    int failures = 0;
    Rng rng(poyo_test::Seed() ^ 0x9009);
    // 1. Ubfx & Bfi across bitfield geometries.
    {
        Builder b(0x80003000u);
        b.NoteCode(0x80003000u);
        const ValueId r3 = b.Get(GprReg(3));
        const ValueId r4 = b.Get(GprReg(4));
        const std::pair<uint32_t, uint32_t> fields[] = {{0, 1}, {0, 8}, {0, 16}, {8, 8}, {16, 16}, {31, 1}, {5, 19}, {1, 31}};
        ValueId acc = b.ConstI32(0);
        ValueId dst = r4;
        for (auto [lsb, width] : fields) {
            const ValueId ex = b.Ubfx(r3, lsb, width);
            acc = b.Xor(acc, ex);
            dst = b.Bfi(dst, ex, lsb, width);
        }
        b.Set(GprReg(5), acc);
        b.Set(GprReg(6), dst);
        b.Exit(kExitPc);
        const Function f = b.Finish();
        for (const Variant& var : Variants()) {
            Allocation alloc;
            bool skipped = false;
            const uint32_t off = CompileWith(*var.be, f, var.target, alloc, &skipped);
            if (off == ExecMemory::kNoSpace) {
                if (!skipped) ++failures;
                continue;
            }
            for (int i = 0; i < 30; ++i) {
                State s;
                BaseState(s, rng);
                if (!RunBoth(f, off, s, "a64 ubfx/bfi") && ++failures > 5) break;
            }
        }
    }
    // 2. LoadGuard + GLoad* (exercising LDP_W/LDP_X and wraparound) + GStore* (exercising STP_W/STP_X and GStoreRev64).
    {
        Builder b(0x80003000u);
        b.NoteCode(0x80003000u);
        const ValueId src = b.Get(GprReg(3));
        const ValueId dst = b.Get(GprReg(4));
        const ValueId w0 = b.Load32(src);
        const ValueId w1 = b.Load32(b.Add(src, b.ConstI32(4)));
        const ValueId w2 = b.Load32(b.Add(src, b.ConstI32(8)));
        const ValueId w3 = b.Load32(b.Add(src, b.ConstI32(12)));
        const ValueId q0 = b.Load64(b.Add(src, b.ConstI32(16)));
        const ValueId q1 = b.Load64(b.Add(src, b.ConstI32(24)));
        b.Set(GprReg(5), b.Add(b.Xor(w2, w3), b.Trunc(b.Add(q0, q1))));
        b.Store32(dst, w0);
        b.Store32(b.Add(dst, b.ConstI32(4)), w1);
        b.Store32(b.Add(dst, b.ConstI32(8)), b.ConstI32(0x11223344u));
        b.Store32(b.Add(dst, b.ConstI32(12)), b.ConstI32(0x55667788u));
        b.Store32(b.Add(dst, b.ConstI32(16)), w2);
        b.Store32(b.Add(dst, b.ConstI32(20)), w3);
        b.Exit(kExitPc);
        Function f = b.Finish();
        ir::RunDefaultPasses(f);
        const uint32_t srcBases[] = {kMem + 0x100, kMem + 0x101, kMem + 0xFF8, 0x3FFFFFF8u, 0x3FFFFFFCu, 0xFFFFFFFCu};
        const uint32_t dstBases[] = {kMem + 0x200, kMem + 0x203, kMem + 0xFF8, 0x3FFFFFF8u};
        for (const Variant& var : Variants()) {
            Allocation alloc;
            bool skipped = false;
            const uint32_t off = CompileWith(*var.be, f, var.target, alloc, &skipped);
            if (off == ExecMemory::kNoSpace) {
                if (!skipped) ++failures;
                continue;
            }
            for (int cfg : {0, 1}) {
                SetPolicies(cfg);
                for (uint32_t sb : srcBases) {
                    for (uint32_t db : dstBases) {
                        State s;
                        BaseState(s, rng);
                        s.gpr[3] = sb;
                        s.gpr[4] = db;
                        if (!RunBoth(f, off, s, "a64 grouped loads/stores", &rng) && ++failures > 5) break;
                    }
                    if (failures > 5) break;
                }
            }
            SetPolicies(0);
        }
    }
    // 3. Fused CmpF branches (all 4 CR bits incl. NaN) + And->CmpS(0) branch + NaN-oblivious SingleToDouble on SNaN.
    {
        const uint64_t vals[] = {0x0000000000000000ull, 0x8000000000000000ull, 0x3FF0000000000000ull,
                                 0xBFF0000000000000ull, 0x7FF8000000000001ull, 0x7FF0000000000001ull};
        for (uint32_t crBit = 0; crBit < 4 && failures <= 5; ++crBit) {
            Builder b(0x80003000u);
            b.NoteCode(0x80003000u);
            const BlockId bt = b.NewBlock(0x80003004u), bf = b.NewBlock(0x80003008u);
            const ValueId s0 = b.SingleToDouble(b.Get(GprReg(3)));
            const ValueId a = b.FAddS(s0, b.Ps0(b.Get(FprReg(1))));
            b.Branch(b.CrBit(b.CmpF(a, b.Ps0(b.Get(FprReg(2)))), crBit), bt, bf);
            b.Seal(bt);
            b.Seal(bf);
            b.SetInsertBlock(bt);
            b.Set(GprReg(5), b.ConstI32(11));
            b.Exit(kExitPc);
            b.SetInsertBlock(bf);
            b.Set(GprReg(5), b.ConstI32(22));
            b.Exit(kExitPc + 4);
            Function f = b.Finish();
            ir::RunDefaultPasses(f);
            for (const Variant& var : Variants()) {
                Allocation alloc;
                bool skipped = false;
                const uint32_t off = CompileWith(*var.be, f, var.target, alloc, &skipped);
                if (off == ExecMemory::kNoSpace) {
                    if (!skipped) ++failures;
                    continue;
                }
                for (uint64_t va : vals) {
                    for (uint64_t vb : vals) {
                        State s{};
                        s.gpr[3] = (va == 0x7FF0000000000001ull) ? 0x7F800001u : 0x3F800000u;
                        s.fpr[1].ps0 = va;
                        s.fpr[2].ps0 = vb;
                        if (!RunBoth(f, off, s, "a64 fused CmpF") && ++failures > 5) break;
                    }
                    if (failures > 5) break;
                }
            }
        }
    }
    CHECK_EQ(failures, 0);
}

TEST(a64_psq_pack_unpack_boundaries) {
    const uint64_t doubles[] = {
        0x0000000000000000ull, 0x8000000000000000ull,
        0x3FF0000000000000ull, 0xBFF0000000000000ull,
        0x380FFFFFE0000000ull, 0x3810000000000000ull,
        0x36A0000000000000ull, 0xB6A0000000000000ull,
        0x7FF0000000000000ull, 0xFFF0000000000000ull,
        0x7FF0000000000001ull, 0x7FF8000000000001ull,
    };
    Builder b(0x80001000u);
    b.NoteCode(0x80001000u);
    b.SyncFpEnv(b.Get(Reg::Fpscr));
    const ValueId p1 = b.Get(FprReg(1));
    const ValueId packed64 = b.Emit(Op::PsqPackF64, Type::I64, p1);
    const ValueId packed32 = b.Emit(Op::PsqPackF32, Type::I32, p1);
    b.Set(FprReg(2), b.Emit(Op::PsqUnpackF64, Type::V128, packed64));
    b.Set(FprReg(3), b.Emit(Op::PsqUnpackF32, Type::V128, packed32));
    b.Set(GprReg(5), packed32);
    b.Set(GprReg(6), b.Trunc(packed64));
    b.Exit(kExitPc);
    Function f = b.Finish();

    int failures = 0;
    for (const Variant& var : Variants()) {
        Allocation alloc;
        bool skipped = false;
        const uint32_t off = CompileWith(*var.be, f, var.target, alloc, &skipped);
        if (off == ExecMemory::kNoSpace) {
            if (!skipped) ++failures;
            continue;
        }
        for (uint32_t fpscr = 0; fpscr < 8 && failures <= 5; ++fpscr) {
            for (size_t i = 0; i < std::size(doubles) && failures <= 5; ++i) {
                State s{};
                s.fpscr = fpscr;
                s.fpr[1].ps0 = doubles[i];
                s.fpr[1].ps1 = doubles[(i + 3) % std::size(doubles)];
                if (!RunBoth(f, off, s, "a64 PsqPack/Unpack")) ++failures;
            }
        }
    }
    CHECK_EQ(failures, 0);
}
