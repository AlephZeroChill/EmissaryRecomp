// SPDX-License-Identifier: GPL-2.0-or-later
//
// poyo_bench workloads: real Brawl functions from main.dol (read from Disc/ at run time; no retail byte is stored
// anywhere but the generated case file under build/) and synthetic kernels, each wrapped in a hand-encoded guest
// driver loop at the oracle's code window (0x80003000):
//
//   mflr r30 ; r31 = N ; r29 = POOL ; r28 = OUT ; r27 = 0 ; <prologue>
//   loop: r26 = (r31 & 63) * 8 ; <body: arguments, bl target, fold the result into r27 / OUT> ; r31 -= 1 ; bne loop
//   mtlr r30 ; blr                                   (LR = the end pc on entry: Dolphin's `b .`, PoyoPC's stop hook)
//   <helper functions of synthetic kernels>
//
// Memory: main.dol's sections (bss zeroed first), the workload's POOL data at 0x90800000, OUT (zeroed) at
// 0x90900000, a zeroed stack below r1 = 0x90F00000. Read back for comparison: OUT, the top of the stack, and every
// writable DOL byte (data, sdata, bss).
#pragma once

#include "oracle_protocol.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace bench {

inline constexpr uint32_t kPool = 0x90800000u;
inline constexpr uint32_t kPoolSize = 0x00010000u;
inline constexpr uint32_t kOut = 0x90900000u;
inline constexpr uint32_t kOutSize = 0x00010000u;
inline constexpr uint32_t kStackTop = 0x90F00000u;
inline constexpr uint32_t kStackZero = 0x00010000u;  // zeroed below the stack top
inline constexpr uint32_t kStackRead = 0x00004000u;  // compared below the stack top

struct DolImage {
    std::vector<uint8_t> file;
    struct Section {
        uint32_t address, size, offset;
        bool text;
    };
    std::vector<Section> sections;
    uint32_t bssAddress = 0, bssSize = 0, entry = 0;
    uint32_t r2 = 0, r13 = 0;  // small-data bases, decoded from __init_registers
    std::map<std::string, uint32_t> symbols;  // MAP name -> address

    bool Load(const std::string& dolPath, const std::string& mapPath, std::string* error);
    uint32_t Symbol(const std::string& name) const {
        auto it = symbols.find(name);
        return it == symbols.end() ? 0 : it->second;
    }
};

struct WorkloadInfo {
    std::string name;
    std::string kind;    // "dol" or "synthetic"
    std::string target;  // symbol / address description
};

// The workload names, in order.
std::vector<WorkloadInfo> ListWorkloads(const DolImage& dol);

// Builds the case of workload `index` with `iterations` loop trips. False when the workload is unavailable (a
// symbol missing from the MAP).
bool BuildWorkloadCase(const DolImage& dol, size_t index, uint32_t iterations, uint32_t caseId, oracle::Case& out,
                       std::string* error);

// Expected OUT bytes for workloads that know them (the LZ decompressor: the original data). Empty: no check.
std::vector<uint8_t> ExpectedOut(size_t index);

}  // namespace bench
