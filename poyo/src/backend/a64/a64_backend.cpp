// Poyo AArch64 backend: backend::Backend over the region compiler (a64_compile.cpp) and the stubs (a64_stubs.cpp):
// placement in the code arena, position-dependent patches, W^X publication.
#include "backend/a64/a64_backend.h"

#include "backend/a64/a64_compile.h"
#include "runtime/jit_abi.h"

#include <cstring>

namespace poyo::a64 {
namespace {

class A64Backend final : public backend::Backend {
public:
    explicit A64Backend(const A64Options& options) noexcept : options_(options) {
        for (uint8_t r = 19; r <= 22; ++r) target_.intRegs.push_back(r);
        for (uint8_t r = 0; r <= 11; ++r) target_.intRegs.push_back(r);
        target_.intCallerSaved = 0x3FFFFull;  // x0-x17
        for (uint8_t r = 0; r <= 26; ++r) target_.vecRegs.push_back(r);
        target_.vecCallerSaved = 0xFFFFFFFFull;  // v8-v15 keep only 64 bits: caller-saved for V128 values
        target_.spillBytes = abi::kSpillBytes;
        // Integer ops whose first instruction reads every operand (later ones only the result or temporaries): the
        // result may reuse a dying `a`'s register (regalloc.h tiedOps), so loop updates need no edge move.
        for (ir::Op op : {ir::Op::Add, ir::Op::Sub, ir::Op::Mul, ir::Op::MulHS, ir::Op::MulHU, ir::Op::And, ir::Op::Or,
                          ir::Op::Xor, ir::Op::AndC, ir::Op::OrC, ir::Op::Nand, ir::Op::Nor, ir::Op::Eqv, ir::Op::Shl,
                          ir::Op::Shr, ir::Op::Sar, ir::Op::ShlI, ir::Op::ShrI, ir::Op::SarI, ir::Op::RotlI,
                          ir::Op::Rotl, ir::Op::Ubfx, ir::Op::Bfi, ir::Op::Cntlz, ir::Op::Extsb, ir::Op::Extsh,
                          ir::Op::Neg, ir::Op::Not})
            target_.tiedOps[static_cast<size_t>(op)] = true;
    }

    const ir::TargetRegs& Target() const noexcept override { return target_; }

    bool EmitStubs(ExecMemory& exec, const backend::RuntimeSymbols& symbols, backend::StubOffsets& out,
                   std::string* error) noexcept override {
        Emitter e;
        backend::StubOffsets offsets;
        if (!EmitStubCode(symbols, e, offsets, error)) return false;
        const uint32_t size = static_cast<uint32_t>(e.words().size() * 4);
        const uint32_t at = exec.AllocCode(size, 16);
        if (at != 0) {
            if (error) *error = at == ExecMemory::kNoSpace ? "a64: code arena full" : "a64: stubs must be the first code";
            return false;
        }
        exec.BeginWrite();
        std::memcpy(exec.Writable(0), e.words().data(), size);
        exec.Publish(0, size);
        // The backend's data: GQR table (64 B) + SDA base table (16 B), all clear.
        const uint32_t table = exec.AllocData(80, 64);
        if (table == ExecMemory::kNoSpace) {
            if (error) *error = "a64: data arena full";
            return false;
        }
        std::memset(exec.Data(table), 0, 80);
        offsets.constData = table;
        offsets.gqrTable = table;
        offsets.sdaTable = table + 64;
        offsets.dataEnd = exec.dataUsed();
        out = offsets;
        return true;
    }

    bool Compile(const ir::Function& f, const ir::Allocation& alloc, const backend::RegionEnv& env,
                 backend::CompiledCode& out, std::string* error) noexcept override {
        if (!env.exec || alloc.order.empty() || alloc.order[0] != 0) {
            if (error) *error = "a64: no ExecMemory or no entry block";
            return false;
        }
        if (alloc.spillBytesUsed > abi::kSpillBytes) {
            if (error) *error = "a64: allocation needs more spill bytes than State::scratch has";
            return false;
        }
        ExecMemory& exec = *env.exec;
        const uint64_t targetCapacity = env.targetArenaCapacity ? env.targetArenaCapacity : exec.codeCapacity();
        RegionCode rc;
        bool far = options_.farBranches;
        if (!CompileRegion(f, alloc, env, options_, targetCapacity, far, rc, error)) {
            if (far || !rc.e.rangeError()) return false;
            far = true;  // a label branch did not reach: long forms everywhere
            if (!CompileRegion(f, alloc, env, options_, targetCapacity, far, rc, error)) return false;
        }
        std::vector<uint32_t>& words = rc.e.words();
        const uint32_t size = static_cast<uint32_t>(words.size() * 4);
        const uint32_t at = env.tier == Tier::Dragoon ? exec.AllocDragoon(size, 16) : exec.AllocCode(size, 16);
        if (at == ExecMemory::kNoSpace) {
            if (error) *error = "a64: code arena full";
            return false;
        }
        const uint64_t base = reinterpret_cast<uint64_t>(exec.Executable(at));
        out.relocs = rc.relocs;
        for (const Patch& p : rc.patches) {
            uint32_t& w = words[p.pos / 4];
            if (p.kind == Patch::Adrp) {
                const uint64_t target = reinterpret_cast<uint64_t>(exec.Data(p.aux));
                const int64_t pages = static_cast<int64_t>(target >> 12) - static_cast<int64_t>((base + p.pos) >> 12);
                if (pages < -(int64_t{1} << 20) || pages >= (int64_t{1} << 20)) {
                    if (error) *error = "a64: data arena out of ADRP reach";
                    return false;
                }
                const uint32_t v = static_cast<uint32_t>(pages);
                w |= ((v & 3u) << 29) | (((v >> 2) & 0x7FFFFu) << 5);
                words[p.pos / 4 + 1] |= static_cast<uint32_t>(target & 0xFFFu) << 10;  // ldrb: unscaled imm12
                out.relocs.push_back(backend::Reloc{p.pos, backend::RelocKind::A64Adrp, p.aux});
            } else {
                const int64_t delta = static_cast<int64_t>(p.aux) - static_cast<int64_t>(at) - p.pos;
                if (!Emitter::BRelInRange(delta)) {
                    if (error) *error = "a64: stub out of branch reach";
                    return false;
                }
                w |= static_cast<uint32_t>(delta >> 2) & 0x03FFFFFFu;
                out.relocs.push_back(backend::Reloc{p.pos, backend::RelocKind::A64Branch26, p.aux});
            }
        }
        exec.BeginWrite();
        std::memcpy(exec.Writable(at), words.data(), size);
        exec.Publish(at, size);
        out.offset = at;
        out.size = size;
        return true;
    }

    const char* HelperStubName(size_t index) const noexcept override {
        static constexpr const char* kNames[kStubCount] = {
            "poyo_stub_store1",    "poyo_stub_store2",  "poyo_stub_store4", "poyo_stub_store8",
            "poyo_stub_gqr_write", "poyo_stub_psq_ld0", "poyo_stub_psq_ld1", "poyo_stub_psq_st0",
            "poyo_stub_psq_st1",   "poyo_stub_fetch_exit", "poyo_stub_promote",
        };
        return index < kStubCount ? kNames[index] : nullptr;
    }

private:
    A64Options options_;
    ir::TargetRegs target_;
};

}  // namespace

std::unique_ptr<backend::Backend> CreateA64Backend(const A64Options& options) noexcept {
    return std::make_unique<A64Backend>(options);
}

}  // namespace poyo::a64

namespace poyo::backend {
std::unique_ptr<Backend> CreateA64Backend() noexcept { return a64::CreateA64Backend(a64::A64Options{}); }
}  // namespace poyo::backend
