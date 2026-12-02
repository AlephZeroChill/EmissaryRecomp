// Helpers for the precompile tests: small guest programs and main.dol loading (read from Disc/ or POYO_MAIN_DOL).
#pragma once

#include "runtime_test_util.h"

#include "loader/loader.h"
#include "runtime/introspect.h"

#include <cstdlib>
#include <string>
#include <vector>

namespace cache_test {

inline poyo::EngineOptions PrecompileOptions(uint32_t threads = 0) {
    poyo::EngineOptions o;
    o.compileThreads = threads;
    return o;
}

// main(r3 = n) at org: loops n times calling helper(i) = 3 * i + k, accumulates into r3 and stores partial sums at
// `data`; helper at org + 0x400. Two regions (main, helper) plus nothing else.
inline rt_test::Asm SumMain(uint32_t org, uint32_t data) {
    using namespace rt_test;
    Asm a(org);
    const int loop = a.Label();
    a.stwu(r1, -32, r1);
    a.mflr(r0);
    a.stw(r0, 36, r1);
    a.stw(r31, 28, r1);
    a.stw(r30, 24, r1);
    a.stw(r29, 20, r1);
    a.mr(r31, r3);
    a.li(r30, 0);
    a.li(r29, 0);
    a.Bind(loop);
    a.addi(r29, r29, 1);
    a.mr(r3, r29);
    a.blTo(org + 0x400);
    a.add(r30, r30, r3);
    a.LoadImm(r8, data);
    a.slwi(r9, r29, 2);
    a.stwx(r30, r8, r9);
    a.cmpw(0, r29, r31);
    a.blt(loop);
    a.mr(r3, r30);
    a.lwz(r29, 20, r1);
    a.lwz(r30, 24, r1);
    a.lwz(r31, 28, r1);
    a.lwz(r0, 36, r1);
    a.mtlr(r0);
    a.addi(r1, r1, 32);
    a.blr();
    a.Finish();
    return a;
}

inline rt_test::Asm SumHelper(uint32_t org, int32_t k) {
    using namespace rt_test;
    Asm a(org + 0x400);
    a.mullw(r4, r3, r3);  // r4 = i * i (unused by the result, exercises mul)
    a.slwi(r5, r3, 1);
    a.add(r3, r3, r5);
    a.addi(r3, r3, k);  // the fourth word (tests patch k there)
    // LR rewritten with its own value: not a small leaf the frontend would inline, so the program stays two regions
    // (r0 is free here: SumMain reloads it from its frame).
    a.mflr(r0);
    a.mtlr(r0);
    a.blr();
    a.Finish();
    return a;
}

// n * (n + 1) / 2 * 3 + k * n
inline uint32_t SumExpected(uint32_t n, int32_t k) {
    return 3 * (n * (n + 1) / 2) + static_cast<uint32_t>(k) * n;
}

inline uint32_t LiR3(int32_t v) { return interp_test::DForm(rt_test::Opcode::Addi, 3, 0, v); }

// Calls pc on a fresh state with r3 = arg; returns r3 (and the exit kind through *kind).
inline uint32_t CallR3(poyo::Engine& e, uint32_t pc, uint32_t arg, poyo::ExitKind* kind = nullptr) {
    poyo::State s = rt_test::NewState();
    s.gpr[3] = arg;
    const poyo::RunResult r = e.Call(s, pc);
    if (kind) *kind = r.kind;
    return s.gpr[3];
}

// ---- main.dol (Disc/DATA/sys/main.dol or POYO_MAIN_DOL)
struct MainDol {
    std::vector<uint8_t> file;
    poyo::loader::DolImage image;
    bool Load() {
        const char* env = std::getenv("POYO_MAIN_DOL");
        const std::string path = env && *env ? env : POYO_DISC_DIR "/DATA/sys/main.dol";
        std::FILE* f = std::fopen(path.c_str(), "rb");
        if (!f) {
            std::fprintf(stderr, "  main.dol: %s not found, skipped\n", path.c_str());
            return false;
        }
        uint8_t buf[1 << 16];
        size_t n;
        while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) file.insert(file.end(), buf, buf + n);
        std::fclose(f);
        std::string error;
        if (!poyo::loader::ParseDol(file.data(), file.size(), image, &error)) {
            std::fprintf(stderr, "  main.dol: %s\n", error.c_str());
            return false;
        }
        return true;
    }
};

inline uint64_t EnvU64(const char* name, uint64_t fallback) {
    const char* s = std::getenv(name);
    return s && *s ? std::strtoull(s, nullptr, 0) : fallback;
}

}  // namespace cache_test
