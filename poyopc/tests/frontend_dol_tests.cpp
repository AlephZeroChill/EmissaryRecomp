// Frontend on real code: Brawl's main.dol, read from Disc/ at run time (skipped silently without it; no retail byte is
// ever copied into the repository). Its text and data sections are loaded into a GuestMemory per the DOL header;
// region entries are the DOL entry point and every `bl` target inside a text section. Every region must build, verify
// before and after the default passes, and allocate (and pass CheckAllocation) with x86-64-like and AArch64-like
// register files and the real spill area (jit_abi.h kSpillBytes). Prints: regions, instructions, blocks, allocation
// failures, State homes, Interp fallbacks by opcode, build times. POYO_MAIN_DOL overrides the path;
// POYO_DOL_MAX_REGIONS caps the count (0 = all).
#include "harness.h"
#include "frontend_test_util.h"

#include "ir/passes.h"
#include "ir/print.h"
#include "ir/regalloc.h"
#include "ir/verify.h"
#include "runtime/jit_abi.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace poyopc;
using namespace poyopc::ir;
using namespace fe_test;
using isa::Opcode;

namespace {

using Clock = std::chrono::steady_clock;
double Ms(Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double, std::milli>(b - a).count(); }

uint32_t Be32(const std::vector<uint8_t>& d, size_t off) {
    return (uint32_t{d[off]} << 24) | (uint32_t{d[off + 1]} << 16) | (uint32_t{d[off + 2]} << 8) | d[off + 3];
}

bool ReadFile(const char* path, std::vector<uint8_t>& out) {
    std::FILE* f = std::fopen(path, "rb");
    if (!f) return false;
    uint8_t buf[1 << 16];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.insert(out.end(), buf, buf + n);
    std::fclose(f);
    return true;
}

struct Section {
    uint32_t address, size;
};

// The DOL loaded into memory, its sections and its function entries (the entry point and every bl target).
struct Dol {
    std::vector<uint8_t> file;
    std::vector<Section> text, all;
    std::vector<uint32_t> entries;
    uint32_t entryPoint = 0;

    bool Load() {
        const char* env = std::getenv("POYO_MAIN_DOL");
        const std::string path = env && *env ? env : POYO_DISC_DIR "/DATA/sys/main.dol";
        if (!ReadFile(path.c_str(), file) || file.size() < 0x100) {
            std::fprintf(stderr, "main.dol: %s not found, skipped\n", path.c_str());
            return false;
        }
        for (int i = 0; i < 18; ++i) {
            const uint32_t off = Be32(file, 4 * i), addr = Be32(file, 0x48 + 4 * i), size = Be32(file, 0x90 + 4 * i);
            if (size == 0 || static_cast<size_t>(off) + size > file.size()) continue;
            all.push_back({addr, size});
            if (i < 7) text.push_back({addr, size});
        }
        entryPoint = Be32(file, 0xE0);
        return true;
    }
    const uint8_t* Bytes(size_t i) const { return file.data() + Be32(file, 4 * SectionIndex(i)); }
    size_t SectionIndex(size_t i) const {  // index into the header of all[i]
        size_t k = 0;
        for (int s = 0; s < 18; ++s) {
            const uint32_t off = Be32(file, 4 * s), size = Be32(file, 0x90 + 4 * s);
            if (size == 0 || static_cast<size_t>(off) + size > file.size()) continue;
            if (k++ == i) return static_cast<size_t>(s);
        }
        return 0;
    }
    template <typename WriteFn>
    void Place(WriteFn write) const {
        for (size_t i = 0; i < all.size(); ++i) write(all[i].address, Bytes(i), all[i].size);
    }
    bool InText(uint32_t a) const {
        for (const Section& s : text)
            if (a - s.address < s.size) return true;
        return false;
    }
    void FindEntries(const Bus& bus) {
        entries = {entryPoint};
        for (const Section& s : text) {
            for (uint32_t a = s.address; a < s.address + s.size; a += 4) {
                const uint32_t w = BusRead32(bus, a);
                if (isa::Decode(w) != Opcode::B || !isa::Lk(w) || isa::Aa(w)) continue;
                const uint32_t target = a + static_cast<uint32_t>(isa::Li(w));
                if (InText(target)) entries.push_back(target);
            }
        }
        std::sort(entries.begin(), entries.end());
        entries.erase(std::unique(entries.begin(), entries.end()), entries.end());
    }
};

}  // namespace

TEST(frontend_main_dol_regions) {
    Dol dolFile;
    if (!dolFile.Load()) return;
    std::string err;
    auto mem = GuestMemory::Create(&err);
    REQUIRE(mem != nullptr);
    dolFile.Place([&](uint32_t a, const uint8_t* b, uint32_t n) { mem->Write(a, b, n); });
    const Bus bus = mem->MakeBus();
    dolFile.FindEntries(bus);
    std::vector<uint32_t> entries = dolFile.entries;
    const uint64_t cap = EnvCount("POYO_DOL_MAX_REGIONS", 0);
    if (cap && entries.size() > cap) entries.resize(cap);

    const TargetRegs target = [] {
        TargetRegs t = X64Regs();
        t.spillBytes = abi::kSpillBytes;
        return t;
    }();
    const TargetRegs targetA64 = [] {
        TargetRegs t = A64Regs();
        t.spillBytes = abi::kSpillBytes;
        return t;
    }();
    uint64_t homed = 0, allocFailuresA64 = 0;
    uint64_t instructions = 0, blocks = 0, blocksAfter = 0, insts = 0, fallbacks = 0, allocFailures = 0;
    uint64_t verifyFailures = 0, maxSpill = 0, largest = 0;
    uint64_t byOpcode[frontend::kStatOpcodes] = {};
    double buildMs = 0, passMs = 0, allocMs = 0;
    std::vector<std::string> failures;
    for (uint32_t pc : entries) {
        Function f;
        frontend::RegionStats st;
        const auto t0 = Clock::now();
        if (!frontend::BuildRegion(bus, pc, {}, f, &err, &st)) {
            CHECK_MSG(false, "%08x: %s", pc, err.c_str());
            continue;
        }
        const auto t1 = Clock::now();
        instructions += st.instructions;
        blocks += st.blocks;
        largest = std::max<uint64_t>(largest, st.instructions);
        fallbacks += st.interpFallbacks;
        for (uint32_t i = 0; i < frontend::kStatOpcodes; ++i) byOpcode[i] += st.interpByOpcode[i];
        if (!Verify(f, &err)) {
            ++verifyFailures;
            if (verifyFailures <= 3) CHECK_MSG(false, "%08x: verify after BuildRegion: %s", pc, err.c_str());
            continue;
        }
        const auto t2 = Clock::now();
        RunDefaultPasses(f);
        FuseCompareBranches(f);
        const auto t3 = Clock::now();
        if (!Verify(f, &err)) {
            ++verifyFailures;
            if (verifyFailures <= 3) CHECK_MSG(false, "%08x: verify after passes: %s", pc, err.c_str());
            continue;
        }
        blocksAfter += f.blocks.size();
        for (const Block& b : f.blocks) insts += b.insts.size();
        Allocation a;
        const auto t4 = Clock::now();
        const bool ok = Allocate(f, target, a, &err);
        const auto t5 = Clock::now();
        buildMs += Ms(t0, t1);
        passMs += Ms(t2, t3);
        allocMs += Ms(t4, t5);
        if (!ok) {
            ++allocFailures;
            char buf[256];
            std::snprintf(buf, sizeof buf, "%08x (%u instructions, %u blocks): %s", pc, st.instructions, st.blocks,
                          err.c_str());
            failures.push_back(buf);
            continue;
        }
        maxSpill = std::max<uint64_t>(maxSpill, a.spillBytesUsed);
        if (!CheckAllocation(f, target, a, &err)) CHECK_MSG(false, "%08x: CheckAllocation: %s", pc, err.c_str());
        for (ValueId v = 0; v < f.insts.size(); ++v)
            homed += a.loc[v].kind == LocKind::StateRemat && f.insts[v].op != Op::LoadReg;
        Allocation a64;
        if (!Allocate(f, targetA64, a64, &err)) {
            ++allocFailuresA64;
            CHECK_MSG(false, "%08x: allocate (AArch64 registers): %s", pc, err.c_str());
        } else if (!CheckAllocation(f, targetA64, a64, &err)) {
            CHECK_MSG(false, "%08x: CheckAllocation (AArch64 registers): %s", pc, err.c_str());
        }
    }
    const double n = static_cast<double>(entries.size());
    std::fprintf(stderr,
                 "main.dol: %zu regions, %llu instructions (largest %llu), %llu blocks (%llu after passes), "
                 "%llu IR insts after passes\n"
                 "  build %.1f us/region (%.0f ns/instruction), passes %.1f us/region, allocate %.1f us/region\n"
                 "  allocation failures (%u-byte spill area): x64 %llu, a64 %llu; max spill used %llu bytes; "
                 "%llu values in State homes (x64); verify failures: %llu\n"
                 "  Interp fallbacks: %llu (%.3f%% of instructions):",
                 entries.size(), static_cast<unsigned long long>(instructions),
                 static_cast<unsigned long long>(largest), static_cast<unsigned long long>(blocks),
                 static_cast<unsigned long long>(blocksAfter), static_cast<unsigned long long>(insts),
                 1000.0 * buildMs / n, 1e6 * buildMs / static_cast<double>(instructions ? instructions : 1),
                 1000.0 * passMs / n, 1000.0 * allocMs / n, abi::kSpillBytes,
                 static_cast<unsigned long long>(allocFailures), static_cast<unsigned long long>(allocFailuresA64),
                 static_cast<unsigned long long>(maxSpill), static_cast<unsigned long long>(homed),
                 static_cast<unsigned long long>(verifyFailures), static_cast<unsigned long long>(fallbacks),
                 100.0 * static_cast<double>(fallbacks) / static_cast<double>(instructions ? instructions : 1));
    std::vector<std::pair<uint64_t, uint32_t>> ranked;
    for (uint32_t i = 0; i < isa::kOpcodeCount; ++i)
        if (byOpcode[i]) ranked.push_back({byOpcode[i], i});
    std::sort(ranked.rbegin(), ranked.rend());
    for (const auto& r : ranked)
        std::fprintf(stderr, " %s %llu", isa::Mnemonic(static_cast<Opcode>(r.second)),
                     static_cast<unsigned long long>(r.first));
    std::fprintf(stderr, "\n");
    for (size_t i = 0; i < failures.size() && i < 10; ++i)
        std::fprintf(stderr, "  allocation failure: %s\n", failures[i].c_str());
    CHECK_EQ(verifyFailures, 0u);
    // Every region allocates since State homes (regions with many calls carry a phi per modified register through
    // every join: over 100 live 16-byte FPR phis in the worst ones, more than the spill area holds; their own State
    // fields hold them instead).
    CHECK_MSG(allocFailures == 0, "%llu regions failed to allocate (listed above)",
              static_cast<unsigned long long>(allocFailures));
}

// The regions that needed more than the spill area before State homes (FP-heavy, calls in loops, over 100 live V128
// phis): they must allocate on both register files and pass CheckAllocation, most of their spilled values must be in
// State homes, and the functions must give the reference interpreter's results in the allocated IR modes.
TEST(frontend_main_dol_spill_heavy_regions) {
    Dol dolFile;
    if (!dolFile.Load()) return;
    static constexpr uint32_t kEntries[] = {0x80034998u, 0x80080B40u, 0x802FDD08u, 0x80313794u, 0x8031ED68u,
                                            0x8037D738u};
    std::string err;
    {
        auto mem = GuestMemory::Create(&err);
        REQUIRE(mem != nullptr);
        dolFile.Place([&](uint32_t a, const uint8_t* b, uint32_t n) { mem->Write(a, b, n); });
        const Bus bus = mem->MakeBus();
        for (uint32_t pc : kEntries) {
            Function f;
            REQUIRE(frontend::BuildRegion(bus, pc, {}, f, &err));
            RunDefaultPasses(f);
            FuseCompareBranches(f);
            for (TargetRegs t : {X64Regs(), A64Regs()}) {
                t.spillBytes = abi::kSpillBytes;
                Allocation a;
                if (!Allocate(f, t, a, &err)) {
                    CHECK_MSG(false, "%08x: allocate: %s", pc, err.c_str());
                    continue;
                }
                CHECK_MSG(CheckAllocation(f, t, a, &err), "%08x: CheckAllocation: %s", pc, err.c_str());
                uint64_t homedValues = 0;
                for (ValueId v = 0; v < f.insts.size(); ++v)
                    homedValues += a.loc[v].kind == LocKind::StateRemat && f.insts[v].op != Op::LoadReg;
                CHECK_MSG(homedValues >= 40, "%08x: only %llu values in State homes", pc,
                          static_cast<unsigned long long>(homedValues));
                CHECK(a.spillBytesUsed <= abi::kSpillBytes / 2);
            }
        }
    }
    Differ d;
    if (!d.ReadableWindowEnd()) return;
    dolFile.Place([&](uint32_t a, const uint8_t* b, uint32_t n) { d.LoadImage(a, b, n); });
    for (const Section& s : dolFile.text) d.ProtectCode(s.address, s.size);
    constexpr uint32_t kScratch = 0x81000000u, kScratchSize = 0x20000u, kStack = 0x81200000u, kEndPc = 0x817FFFF0u;
    Rng rng(poyo_test::Seed() ^ 0x5B111);
    for (uint32_t pc : kEntries)
        for (int run = 0; run < 4; ++run) {
            Program p;
            char name[48];
            std::snprintf(name, sizeof name, "main.dol@%08x run %d", pc, run);
            p.name = name;
            p.entry = pc;
            p.end = kEndPc;
            p.dataWindows = false;
            p.maxInstructions = 200000;
            RandomState(p.init, rng);
            for (uint32_t r = 0; r < 32; ++r)
                p.init.gpr[r] = rng.Chance(50) ? kScratch + 4 * rng.Below(kScratchSize / 8) : rng.Below(0x100);
            p.init.gpr[1] = kStack;
            p.init.lr = kEndPc;
            p.init.ctr = rng.Below(16);
            MemBlock scratch{kScratch, std::vector<uint8_t>(kScratchSize)};
            for (uint32_t k = 0; k < kScratchSize; k += 4) {
                const uint32_t v = rng.Chance(30) ? kScratch + 4 * rng.Below(kScratchSize / 8) : rng.Below(64);
                for (int j = 0; j < 4; ++j) scratch.bytes[k + j] = static_cast<uint8_t>(v >> (24 - 8 * j));
            }
            p.mem.push_back(std::move(scratch));
            p.compare.push_back({kStack - 0x4000, 0x4100});
            p.compare.push_back({kScratch, kScratchSize});
            std::string diff;
            CHECK_MSG(d.Run(p, &diff), "%s", diff.c_str());
        }
    const DiffStats& st = d.stats();
    std::fprintf(stderr, "spill-heavy regions: %llu runs, %llu compared, %llu skipped, %llu regions, %llu allocation "
                 "failures\n", static_cast<unsigned long long>(st.programs), static_cast<unsigned long long>(st.compared),
                 static_cast<unsigned long long>(st.skipped + st.selfModifying),
                 static_cast<unsigned long long>(st.regions), static_cast<unsigned long long>(st.allocFailures));
    CHECK_EQ(st.allocFailures, 0u);
}

// main.dol functions on synthetic inputs: r3..r10 point into a random scratch area, r1 is a stack, LR returns to an
// invalid word; each function runs in the reference interpreter and in compiled regions (plain and allocated). Calls
// run compiled too (every region the execution reaches). Functions that do not return within the budget are skipped.
// POYO_DOL_DIFF_FUNCTIONS (default 400; 0 = all) functions, spread over the whole executable.
TEST(frontend_main_dol_differential) {
    Dol dolFile;
    if (!dolFile.Load()) return;
    Differ d;
    if (!d.ReadableWindowEnd()) {
        std::fprintf(stderr, "main.dol differential: needs a readable window end (POSIX), skipped\n");
        return;
    }
    dolFile.Place([&](uint32_t a, const uint8_t* b, uint32_t n) { d.LoadImage(a, b, n); });
    for (const Section& s : dolFile.text) d.ProtectCode(s.address, s.size);
    {
        std::string err;
        auto mem = GuestMemory::Create(&err);
        REQUIRE(mem != nullptr);
        dolFile.Place([&](uint32_t a, const uint8_t* b, uint32_t n) { mem->Write(a, b, n); });
        dolFile.FindEntries(mem->MakeBus());
    }
    constexpr uint32_t kScratch = 0x81000000u, kScratchSize = 0x20000u, kStack = 0x81200000u, kEndPc = 0x817FFFF0u;
    const uint64_t want = EnvCount("POYO_DOL_DIFF_FUNCTIONS", 400);
    const size_t n = dolFile.entries.size();
    const size_t step = want == 0 || want >= n ? 1 : n / want;
    Rng rng(poyo_test::Seed() ^ 0xD01D01);
    uint64_t failures = 0;
    for (size_t i = 0; i < n; i += step) {
        Program p;
        char name[32];
        std::snprintf(name, sizeof name, "main.dol@%08x", dolFile.entries[i]);
        p.name = name;
        p.entry = dolFile.entries[i];
        p.end = kEndPc;
        p.dataWindows = false;
        p.maxInstructions = 20000;
        RandomState(p.init, rng);
        // Pointers into the scratch area or small integers: random 32-bit values would make some functions access
        // the last bytes of the guest window, where a multi-byte access runs into the guard page.
        for (uint32_t r = 0; r < 32; ++r)
            p.init.gpr[r] = rng.Chance(50) ? kScratch + 4 * rng.Below(kScratchSize / 8) : rng.Below(0x100);
        p.init.gpr[1] = kStack;
        p.init.lr = kEndPc;
        p.init.ctr = rng.Below(16);
        MemBlock scratch{kScratch, std::vector<uint8_t>(kScratchSize)};
        for (uint32_t k = 0; k < kScratchSize; k += 4) {  // small integers and pointers back into the scratch area
            const uint32_t v = rng.Chance(30) ? kScratch + 4 * rng.Below(kScratchSize / 8) : rng.Below(64);
            for (int j = 0; j < 4; ++j) scratch.bytes[k + j] = static_cast<uint8_t>(v >> (24 - 8 * j));
        }
        p.mem.push_back(std::move(scratch));
        p.compare.push_back({kStack - 0x4000, 0x4100});
        std::string diff;
        if (!d.Run(p, &diff)) {
            CHECK_MSG(false, "%s", diff.c_str());
            if (++failures >= 5) break;
        }
    }
    const DiffStats& st = d.stats();
    std::fprintf(stderr,
                 "main.dol differential: %llu functions, %llu compared, %llu skipped (no return within budget), "
                 "%llu skipped (stored into code), %llu regions (%llu ran plain: allocation failed), %llu reference "
                 "instructions\n",
                 static_cast<unsigned long long>(st.programs), static_cast<unsigned long long>(st.compared),
                 static_cast<unsigned long long>(st.skipped), static_cast<unsigned long long>(st.selfModifying),
                 static_cast<unsigned long long>(st.regions), static_cast<unsigned long long>(st.allocFailures),
                 static_cast<unsigned long long>(st.refInstructions));
    CHECK_EQ(st.allocFailures, 0u);
}
