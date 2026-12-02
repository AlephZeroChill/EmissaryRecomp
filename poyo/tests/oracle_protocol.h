// SPDX-License-Identifier: GPL-2.0-or-later
//
// In-memory test case / result types and state diffing used by case_gen.h, frontend_diff_tests, and backend e2e tests.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace oracle {

// Default placement used by the generator (the format allows any start address in MEM1/MEM2).
inline constexpr uint32_t kDefaultStart = 0x80003000;
inline constexpr uint32_t kMaxCodeWords = 1024;        // code window is 4 KiB from `start`
inline constexpr uint32_t kDataBase = 0x80100000;      // default scratch data window (zeroed per case)
inline constexpr uint32_t kDataSize = 0x00010000;
inline constexpr uint32_t kMem2DataBase = 0x90100000;  // second data window in MEM2 (zeroed per case)
inline constexpr uint32_t kDefaultMsr = 0x00002032;    // FP | IR | DR | RI, as Dolphin's BS2 emulation

enum class Status : uint32_t {
    Ok = 0,         // reached endPc
    Exception = 1,  // took an exception (pc = vector, srr0/srr1 valid)
    Timeout = 2,    // budget exhausted before endPc
    Skipped = 3,    // refused the case (bad addresses, too much code, ...)
    Aborted = 4,    // hit an unknown instruction; the state is not meaningful
};

inline const char* StatusName(Status s) {
    switch (s) {
    case Status::Ok: return "ok";
    case Status::Exception: return "exception";
    case Status::Timeout: return "timeout";
    case Status::Skipped: return "skipped";
    case Status::Aborted: return "aborted";
    }
    return "?";
}

// Architectural register state.
struct RegState {
    uint32_t gpr[32];
    uint32_t cr;      // packed 32-bit CR (cr0 in bits 31..28)
    uint32_t lr;
    uint32_t ctr;
    uint32_t xer;     // packed 32-bit XER (SO OV CA, byte count)
    uint32_t fpscr;
    uint32_t msr;
    uint32_t gqr[8];
    uint32_t pc;      // results only: final pc
    uint32_t srr0;    // results only
    uint32_t srr1;    // results only
    uint32_t reserved[5];
    uint64_t fpr[32][2];  // [i][0] = ps0 bits, [i][1] = ps1 bits
};

struct MemInit {
    uint32_t address = 0;
    std::vector<uint8_t> bytes;
};

struct MemRange {
    uint32_t address = 0;
    uint32_t length = 0;
};

struct MemDump {
    uint32_t address = 0;
    std::vector<uint8_t> bytes;
};

struct Case {
    uint32_t id = 0;
    std::string name;
    uint32_t start = kDefaultStart;
    uint32_t endPc = 0;
    uint32_t maxInstructions = 0;
    RegState init{};
    std::vector<uint32_t> code;
    std::vector<MemInit> memInit;
    std::vector<MemRange> memRead;

    uint32_t EndPc() const { return endPc != 0 ? endPc : start + 4u * static_cast<uint32_t>(code.size()); }
    uint32_t MaxInstructions() const { return maxInstructions != 0 ? maxInstructions : 100000u; }
};

struct Result {
    uint32_t id = 0;
    Status status = Status::Skipped;
    uint32_t instructions = 0;
    uint32_t alerts = 0;
    RegState state{};
    std::vector<MemDump> mem;
};

// ---- Comparison helpers (usable by any diff tool) -----------------------------------------------

inline bool IsNaN64(uint64_t b) { return ((b >> 52) & 0x7FF) == 0x7FF && (b & 0xFFFFFFFFFFFFFull) != 0; }

// Field-by-field differences between two results, one line each ("gpr3: 00000001 vs 00000002").
// With nanLoose, two FPR halves that are both NaN compare equal (whatever the payload / sign).
inline std::vector<std::string> DiffResults(const Result& a, const Result& b, bool nanLoose = false) {
    std::vector<std::string> d;
    char line[160];
    auto u32diff = [&](const char* name, uint32_t x, uint32_t y) {
        if (x != y) {
            std::snprintf(line, sizeof(line), "%s: %08x vs %08x", name, x, y);
            d.emplace_back(line);
        }
    };
    if (a.status != b.status) {
        std::snprintf(line, sizeof(line), "status: %s vs %s", StatusName(a.status), StatusName(b.status));
        d.emplace_back(line);
    }
    const RegState& x = a.state;
    const RegState& y = b.state;
    for (int i = 0; i < 32; ++i) {
        char n[16];
        std::snprintf(n, sizeof(n), "r%d", i);
        u32diff(n, x.gpr[i], y.gpr[i]);
    }
    u32diff("cr", x.cr, y.cr);
    u32diff("lr", x.lr, y.lr);
    u32diff("ctr", x.ctr, y.ctr);
    u32diff("xer", x.xer, y.xer);
    u32diff("fpscr", x.fpscr, y.fpscr);
    u32diff("msr", x.msr, y.msr);
    u32diff("pc", x.pc, y.pc);
    if (a.status == Status::Exception || b.status == Status::Exception) {
        u32diff("srr0", x.srr0, y.srr0);
        u32diff("srr1", x.srr1, y.srr1);
    }
    for (int i = 0; i < 8; ++i) {
        char n[16];
        std::snprintf(n, sizeof(n), "gqr%d", i);
        u32diff(n, x.gqr[i], y.gqr[i]);
    }
    for (int i = 0; i < 32; ++i) {
        for (int k = 0; k < 2; ++k) {
            const uint64_t p = x.fpr[i][k], q = y.fpr[i][k];
            if (p == q || (nanLoose && IsNaN64(p) && IsNaN64(q))) continue;
            std::snprintf(line, sizeof(line), "f%d.ps%d: %016llx vs %016llx", i, k, static_cast<unsigned long long>(p),
                          static_cast<unsigned long long>(q));
            d.emplace_back(line);
        }
    }
    const size_t nm = a.mem.size() < b.mem.size() ? a.mem.size() : b.mem.size();
    for (size_t m = 0; m < nm; ++m) {
        const MemDump& ma = a.mem[m];
        const MemDump& mb = b.mem[m];
        const size_t n = ma.bytes.size() < mb.bytes.size() ? ma.bytes.size() : mb.bytes.size();
        for (size_t i = 0; i < n; ++i) {
            if (ma.bytes[i] != mb.bytes[i]) {
                std::snprintf(line, sizeof(line), "mem[%08x]: %02x vs %02x (first differing byte)",
                              ma.address + static_cast<uint32_t>(i), ma.bytes[i], mb.bytes[i]);
                d.emplace_back(line);
                break;
            }
        }
    }
    return d;
}

}  // namespace oracle
