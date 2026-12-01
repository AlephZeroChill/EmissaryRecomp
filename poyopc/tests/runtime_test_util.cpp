#include "runtime_test_util.h"

#include "base/base.h"
#include "isa/fpenv.h"

#include <cstring>

namespace rt_test {

int Asm::Label() {
    labels_.push_back(-1);
    return static_cast<int>(labels_.size() - 1);
}

void Asm::Bind(int label) { labels_[label] = static_cast<int64_t>(words_.size()); }

uint32_t Asm::Address(int label) const {
    if (labels_[label] < 0) poyopc::Fatal("Asm: unbound label %d", label);
    return org_ + 4 * static_cast<uint32_t>(labels_[label]);
}

void Asm::LoadImm(uint32_t d, uint32_t value) {
    lis(d, static_cast<int32_t>(static_cast<int16_t>(value >> 16)));
    ori(d, d, value & 0xFFFFu);
}

void Asm::Branch(int label, bool link) {
    fixups_.push_back({words_.size(), label, false});
    Word(interp_test::B(0, link));
}

void Asm::Cond(int label, uint32_t bo, uint32_t bi) {
    fixups_.push_back({words_.size(), label, true});
    Word(interp_test::Bc(bo, bi, 0));
}

void Asm::Finish() {
    for (const Fixup& f : fixups_) {
        const int32_t disp = static_cast<int32_t>(Address(f.label) - (org_ + 4 * static_cast<uint32_t>(f.index)));
        words_[f.index] |= f.conditional ? (static_cast<uint32_t>(disp) & 0xFFFCu)
                                         : (static_cast<uint32_t>(disp) & 0x03FFFFFCu);
    }
    fixups_.clear();
}

const char* ModeName(Mode m) { return m == Mode::Native ? "native" : "ir"; }

std::unique_ptr<Machine> Machine::Create(Mode mode, poyopc::EngineOptions options) {
    auto m = std::make_unique<Machine>();
    m->mode = mode;
    options.jit = mode == Mode::Native;
    std::string error;
    m->engine = poyopc::Engine::Create(options, &error);
    if (!m->engine) poyopc::Fatal("Engine::Create: %s", error.c_str());
    m->ref = poyopc::GuestMemory::Create(&error);
    if (!m->ref) poyopc::Fatal("GuestMemory::Create: %s", error.c_str());
    m->refBus = m->ref->MakeBus();
    m->native = m->stats().native;
    return m;
}

void Machine::Load(const Asm& a) {
    std::vector<uint8_t> bytes(a.words().size() * 4);
    for (size_t i = 0; i < a.words().size(); ++i) {
        const uint32_t be = poyopc::Bswap32(a.words()[i]);
        std::memcpy(&bytes[i * 4], &be, 4);
    }
    const uint32_t size = static_cast<uint32_t>(bytes.size());
    mem().Write(a.org(), bytes.data(), size);
    engine->InvalidateRange(a.org(), size);
    ref->Write(a.org(), bytes.data(), size);
}

void Machine::Write32(uint32_t address, uint32_t value) {
    const uint32_t be = poyopc::Bswap32(value);
    mem().Write(address, &be, 4);
    engine->InvalidateRange(address, 4);
    ref->Write(address, &be, 4);
}

uint32_t Machine::Read32(uint32_t address) {
    uint32_t v;
    mem().Read(address, &v, 4);
    return poyopc::Bswap32(v);
}

uint32_t Machine::RefRead32(uint32_t address) {
    uint32_t v;
    ref->Read(address, &v, 4);
    return poyopc::Bswap32(v);
}

poyopc::ir::ExitReason Machine::RefCall(poyopc::State& s, uint32_t pc, uint64_t maxInstructions) {
    s.lr = kSentinel;
    return RefRun(s, pc, maxInstructions);
}

poyopc::ir::ExitReason Machine::RefRun(poyopc::State& s, uint32_t pc, uint64_t maxInstructions) {
    poyopc::isa::FpEnvScope fp(s.fpscr);
    s.pc = pc;
    return poyopc::interp::Run(s, refBus, kSentinel, maxInstructions);
}

poyopc::State NewState() {
    poyopc::State s{};
    s.gpr[1] = kStackTop;
    return s;
}

bool SameState(const poyopc::State& a, const poyopc::State& b, std::string* diff, bool comparePc) {
    char buf[32];
    const auto fail = [&](const char* what, uint64_t x, uint64_t y) {
        char out[160];
        std::snprintf(out, sizeof out, "%s: %#llx != %#llx", what, static_cast<unsigned long long>(x),
                      static_cast<unsigned long long>(y));
        if (diff) *diff = out;
        return false;
    };
    for (int i = 0; i < 32; ++i) {
        if (a.gpr[i] != b.gpr[i]) {
            std::snprintf(buf, sizeof buf, "r%d", i);
            return fail(buf, a.gpr[i], b.gpr[i]);
        }
    }
    for (int i = 0; i < 8; ++i) {
        if (a.cr[i] != b.cr[i]) {
            std::snprintf(buf, sizeof buf, "cr%d", i);
            return fail(buf, static_cast<uint64_t>(a.cr[i]), static_cast<uint64_t>(b.cr[i]));
        }
    }
    for (int i = 0; i < 32; ++i) {
        if (a.fpr[i].ps0 != b.fpr[i].ps0 || a.fpr[i].ps1 != b.fpr[i].ps1) {
            std::snprintf(buf, sizeof buf, "f%d", i);
            return fail(buf, a.fpr[i].ps0, b.fpr[i].ps0);
        }
    }
    if (a.lr != b.lr) return fail("lr", a.lr, b.lr);
    if (a.ctr != b.ctr) return fail("ctr", a.ctr, b.ctr);
    if (a.xerCa != b.xerCa) return fail("xer.ca", a.xerCa, b.xerCa);
    if (a.xerSoOv != b.xerSoOv) return fail("xer.soov", a.xerSoOv, b.xerSoOv);
    if (a.fpscr != b.fpscr) return fail("fpscr", a.fpscr, b.fpscr);
    if (a.msr != b.msr) return fail("msr", a.msr, b.msr);
    if (comparePc && a.pc != b.pc) return fail("pc", a.pc, b.pc);
    return true;
}

bool SameMemory(Machine& m, uint32_t address, uint32_t size, std::string* diff) {
    std::vector<uint8_t> x(size), y(size);
    m.mem().Read(address, x.data(), size);
    m.ref->Read(address, y.data(), size);
    for (uint32_t i = 0; i < size; ++i) {
        if (x[i] != y[i]) {
            char buf[96];
            std::snprintf(buf, sizeof buf, "byte at %08X: %02X != %02X", address + i, x[i], y[i]);
            if (diff) *diff = buf;
            return false;
        }
    }
    return true;
}

}  // namespace rt_test
