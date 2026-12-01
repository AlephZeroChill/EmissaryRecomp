#include "backend_x64_test_support.h"

#include "ir_test_support.h"

#include "ir/verify.h"
#include "ir/print.h"
#include "isa/fpenv.h"
#include "mem/layout.h"
#include "runtime/jit_abi.h"

#include <xbyak/xbyak.h>

#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace poyo_x64 {

using namespace poyopc;
using namespace poyopc::ir;
using poyopc::backend::X64Options;

namespace {

thread_local Harness* t_current = nullptr;

void FakeCalleeC(State* s, uint32_t target) noexcept { poyo_test_ir::FakeCallee(*s, target); }

void RecordingSlowStore(void* user, uint32_t address, const uint8_t* bytes, uint32_t size) noexcept {
    auto* u = static_cast<Harness::BusUser*>(user);
    if (u->native) ++u->h->natSlowStores;
    else ++u->h->refSlowStores;
    GuestMemory::SlowStoreRaw(u->m, address, bytes, size);
}

}  // namespace

uint32_t FakeInterpThunk(State* s, uint32_t pc, uint32_t word) noexcept {
    const Bus& bus = *reinterpret_cast<const Bus*>(s->scratch[abi::kSlotBus]);
    return static_cast<uint32_t>(poyo_test_ir::FakeInterp(*s, bus, pc, word));
}

uint32_t TestLookup(State* s, uint32_t pc) noexcept {
    Harness* h = t_current;
    ++h->lookups;
    const uint32_t c = pc & 0x3FFFFFFCu;
    ++h->lookupCount[c];
    if (h->hooks.count(c)) return h->stubs_.hookStub;
    auto it = h->regions_.find(c);
    if (it != h->regions_.end()) return it->second;
    if (h->compileHook) {
        const uint32_t off = h->compileHook(h, s, pc, h->compileUser);
        if (off != Harness::kNoOffset) return off;
    }
    if (h->stopOnUnknown) {
        s->pc = pc;
        return h->stubs_.exitStub;
    }
    return h->fakeStub_;
}

uint32_t TestHook(State* s, uint32_t pc) noexcept {
    Harness* h = t_current;
    h->hookPcs.push_back(pc);
    return h->hookFn ? h->hookFn(s, pc) : 0;
}

Harness::Harness(const X64Options& options) {
    std::string err;
    nat_ = GuestMemory::Create(&err);
    ref_ = GuestMemory::Create(&err);
    if (!nat_ || !ref_) {
        error_ = "GuestMemory: " + err;
        return;
    }
    exec_ = ExecMemory::Create(16u << 20, 1u << 20, &err);
    if (!exec_) {
        error_ = "ExecMemory: " + err;
        return;
    }
    userNat_ = {this, nat_.get(), true};
    userRef_ = {this, ref_.get(), false};
    natBus_ = nat_->MakeBus();
    natBus_.slowStore = &RecordingSlowStore;
    natBus_.user = &userNat_;
    refBus_ = ref_->MakeBus();
    refBus_.slowStore = &RecordingSlowStore;
    refBus_.user = &userRef_;
    X64Options opt = options;
    if (!opt.interpThunk) opt.interpThunk = &FakeInterpThunk;
    backend_ = poyopc::backend::CreateX64Backend(opt);
    poyopc::backend::RuntimeSymbols sym;
    sym.lookup = &TestLookup;
    sym.hook = &TestHook;
    if (!backend_->EmitStubs(*exec_, sym, stubs_, &err)) {
        error_ = "EmitStubs: " + err;
        return;
    }
    validity_ = exec_->AllocData(64, 64);
    *exec_->Data(validity_) = 1;
    if (!EmitFakeStub()) return;
    keep_ = exec_->codeUsed();
    ok_ = true;
}

Harness::~Harness() = default;

bool Harness::EmitFakeStub() {
    using namespace Xbyak::util;
    std::vector<uint8_t> buf(4096);
    Xbyak::ClearError();
    Xbyak::CodeGenerator g(buf.size(), buf.data());
#if defined(_WIN32)
    const Xbyak::Reg64 arg0 = rcx;
    const Xbyak::Reg32 arg1 = edx;
    const uint32_t shadow = 32;
#else
    const Xbyak::Reg64 arg0 = rdi;
    const Xbyak::Reg32 arg1 = esi;
    const uint32_t shadow = 0;
#endif
    Xbyak::Label stop;
    g.cmp(dword[rsp + 8], abi::kSentinelPc);
    g.je(stop, Xbyak::CodeGenerator::T_NEAR);
    if (shadow) g.sub(rsp, shadow);
    g.lea(arg0, ptr[rbx - abi::kCtxBiasX64]);
    g.mov(arg1, eax);
    g.mov(rax, reinterpret_cast<uint64_t>(&FakeCalleeC));
    g.call(rax);
    if (shadow) g.add(rsp, shadow);
    g.ret(8);
    g.L(stop);
    g.mov(dword[rbx + static_cast<int32_t>(offsetof(State, pc)) - abi::kCtxBiasX64], eax);
    g.mov(eax, abi::kStatusStop);
    g.mov(rcx, reinterpret_cast<uint64_t>(exec_->Executable(stubs_.exitStub)));
    g.jmp(rcx);
    if (Xbyak::GetError()) {
        error_ = "fake stub: xbyak error";
        return false;
    }
    const uint32_t size = static_cast<uint32_t>(g.getSize());
    fakeStub_ = exec_->AllocCode(size, 16);
    exec_->BeginWrite();
    std::memcpy(exec_->Writable(fakeStub_), buf.data(), size);
    exec_->Publish(fakeStub_, size);
    return true;
}

void Harness::MaybeReset() {
    if (exec_->codeUsed() > exec_->codeCapacity() / 2) {
        exec_->Reset(keep_);
        regions_.clear();
    }
}

bool Harness::Compile(const Function& f, const TargetRegs& t, uint32_t* offset, std::string* error,
                      Allocation* allocOut) {
    Allocation a;
    std::string err;
    if (!Allocate(f, t, a, &err)) {
        if (error) *error = "Allocate: " + err;
        return false;
    }
    if (!CheckAllocation(f, t, a, &err)) {
        if (error) *error = "CheckAllocation: " + err;
        return false;
    }
    poyopc::backend::RegionEnv env;
    env.exec = exec_.get();
    env.stubs = stubs_;
    env.validityData = validity_;
    poyopc::backend::CompiledCode code;
    if (!backend_->Compile(f, a, env, code, &err)) {
        if (error) *error = "Compile: " + err;
        return false;
    }
    *offset = code.offset;
    if (const char* dump = std::getenv("POYO_X64_DUMP")) {
        if (FILE* fp = std::fopen(dump, "wb")) {
            std::fwrite(exec_->Executable(code.offset), 1, code.size, fp);
            std::fclose(fp);
        }
    }
    if (allocOut) *allocOut = std::move(a);
    return true;
}

__attribute__((no_sanitize("function"))) RunResult Harness::Enter(State& s, uint32_t entry) {
    t_current = this;
    s.scratch[abi::kSlotBus] = reinterpret_cast<uint64_t>(&natBus_);
    using Tramp = uint32_t (*)(State*, uint8_t*, uint32_t);
    const Tramp fn = reinterpret_cast<Tramp>(const_cast<uint8_t*>(exec_->Executable(stubs_.trampoline)));
    RunResult r;
    {
        isa::FpEnvScope env(s.fpscr);
        r.status = fn(&s, nat_->base(), entry);
    }
    r.pc = s.pc;
    r.reason = static_cast<uint32_t>(s.scratch[abi::kSlotExitReason] & 0xFF);
    return r;
}

void Harness::RandomizeMemory(uint64_t seed) {
    poyo_test_ir::Rng rng(seed);
    static const uint32_t kVals[] = {0, 1, 0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFFu, 0x8000u, 0xFF, 0x3F800000u};
    std::vector<uint32_t> words(kCmpSize / 4);
    for (uint32_t& w : words)
        w = rng.Chance(25) ? kVals[rng.Below(sizeof kVals / sizeof kVals[0])] : static_cast<uint32_t>(rng.Next());
    std::vector<uint8_t> bytes(kCmpSize);
    for (size_t i = 0; i < words.size(); ++i) {
        const uint32_t be = Bswap32(words[i]);
        std::memcpy(&bytes[4 * i], &be, 4);
    }
    nat_->Write(kCmpBase, bytes.data(), kCmpSize);
    ref_->Write(kCmpBase, bytes.data(), kCmpSize);
    const uint32_t d0 = (kCmpBase & layout::kWindowMask) >> layout::kDirtyShift;
    std::memset(nat_->DirtyMap() + d0, 0, kCmpSize >> layout::kDirtyShift);
    std::memset(ref_->DirtyMap() + d0, 0, kCmpSize >> layout::kDirtyShift);
}

bool Harness::SameMemory(std::string* diff) {
    std::vector<uint8_t> a(kCmpSize), b(kCmpSize);
    nat_->Read(kCmpBase, a.data(), kCmpSize);
    ref_->Read(kCmpBase, b.data(), kCmpSize);
    for (uint32_t i = 0; i < kCmpSize; ++i)
        if (a[i] != b[i]) {
            if (diff) {
                char buf[96];
                std::snprintf(buf, sizeof buf, "memory 0x%08x: native 0x%02x vs ref 0x%02x", kCmpBase + i, a[i], b[i]);
                *diff = buf;
            }
            return false;
        }
    const uint32_t d0 = (kCmpBase & layout::kWindowMask) >> layout::kDirtyShift;
    for (uint32_t i = 0; i < (kCmpSize >> layout::kDirtyShift); ++i)
        if (nat_->DirtyMap()[d0 + i] != ref_->DirtyMap()[d0 + i]) {
            if (diff) {
                char buf[96];
                std::snprintf(buf, sizeof buf, "dirty block 0x%08x: native %u vs ref %u", kCmpBase + 64 * i,
                              nat_->DirtyMap()[d0 + i], ref_->DirtyMap()[d0 + i]);
                *diff = buf;
            }
            return false;
        }
    return true;
}

bool Harness::Differential(const Function& f, const TargetRegs& t, const State& init, std::string* diff,
                           uint64_t memorySeed) {
    uint32_t offset;
    if (!Compile(f, t, &offset, diff)) return false;
    return DifferentialCompiled(f, offset, init, diff, memorySeed);
}

bool Harness::DifferentialCompiled(const Function& f, uint32_t offset, const State& init, std::string* diff,
                                   uint64_t memorySeed) {
    if (memorySeed) RandomizeMemory(memorySeed);
    State sr = init, sn = init;
    natSlowStores = refSlowStores = 0;
    IrResult rr;
    {
        isa::FpEnvScope env(sr.fpscr);
        sr.scratch[abi::kSlotBus] = reinterpret_cast<uint64_t>(&refBus_);
        rr = poyo_test_ir::RunFake(f, sr, refBus_);
    }
    if (rr.kind == IrExitKind::StepLimit) {
        if (diff) *diff = "reference hit the step limit";
        return false;
    }
    const RunResult rn = Enter(sn, offset);
    const uint32_t wantStatus = rr.kind == IrExitKind::HostExit ? abi::kStatusHostExit : abi::kStatusStop;
    char buf[256];
    if (rn.status != wantStatus || sn.pc != sr.pc ||
        (wantStatus == abi::kStatusHostExit && rn.reason != static_cast<uint32_t>(rr.reason))) {
        if (diff) {
            std::snprintf(buf, sizeof buf, "exit: native status %u pc 0x%08x reason %u vs ref kind %d pc 0x%08x reason %u",
                          rn.status, sn.pc, rn.reason, static_cast<int>(rr.kind), sr.pc,
                          static_cast<uint32_t>(rr.reason));
            *diff = buf;
        }
        return false;
    }
    std::string d;
    if (!poyo_test_ir::SameState(sn, sr, &d)) {
        if (diff) *diff = "state (native vs ref): " + d;
        return false;
    }
    if (!SameMemory(&d)) {
        if (diff) *diff = d;
        return false;
    }
    if (natSlowStores != refSlowStores) {
        if (diff) {
            std::snprintf(buf, sizeof buf, "slow stores: native %u vs ref %u", natSlowStores, refSlowStores);
            *diff = buf;
        }
        return false;
    }
    return true;
}

TargetRegs Limited(const TargetRegs& full, uint32_t nInt, uint32_t nVec) {
    TargetRegs t = full;
    if (t.intRegs.size() > nInt) t.intRegs.resize(nInt);
    if (t.vecRegs.size() > nVec) t.vecRegs.resize(nVec);
    return t;
}

std::vector<FeatureSet> FeatureSets(bool eachOff) {
    std::vector<FeatureSet> out;
    const CpuFeatures host = HostCpuFeatures();
    out.push_back({"host", host});
    out.push_back({"baseline", CpuFeatures{}});
    if (eachOff) {
        static std::string names[static_cast<int>(CpuFeature::Count)];
        for (int i = 0; i < static_cast<int>(CpuFeature::Count); ++i) {
            const auto f = static_cast<CpuFeature>(i);
            if (!HasFeature(host, f)) continue;
            CpuFeatures c = host;
            SetFeature(c, f, false);
            names[i] = std::string("no-") + FeatureName(f);
            out.push_back({names[i].c_str(), c});
        }
    }
    return out;
}

}  // namespace poyo_x64
