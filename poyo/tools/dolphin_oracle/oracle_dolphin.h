// SPDX-License-Identifier: GPL-2.0-or-later
//
// The Dolphin side of the oracle: brings up the minimal set of Brawl Online's Dolphin needed to run
// user-mode PowerPC code (Config, SConfig, System in Wii mode, CoreTiming, Memory, PowerPC with
// Jit64 and the Interpreter, fastmem with the fault handler) and runs one Case at a time.
// Free of Dolphin types so the driver does not include Dolphin headers.
#pragma once

#include <string>

#include "oracle_protocol.h"

namespace oracle {

struct DolphinOptions {
    std::string userDir;        // scratch Dolphin user directory (never the real one)
    bool fprf = false;          // MAIN_FPRF (P+ gameplay rollback: off)
    bool accurateNaNs = false;  // MAIN_ACCURATE_NANS (P+ gameplay rollback: off)
    int useFma = -1;            // SESSION_USE_FMA: -1 = host's (Dolphin default), 0 / 1 forced
    bool fastmem = true;        // MAIN_FASTMEM
    bool verbose = false;
};

// Brings Dolphin up. Call once per process. Returns false (with a message on stderr) on failure.
bool DolphinInit(const DolphinOptions& opts);
void DolphinShutdown();

// Runs one case under the given engine. Resets registers / memory touched by earlier cases first.
Result DolphinRun(const Case& c, Engine engine);

// Benchmark of one case: a cold run (memory prepared as DolphinRun does, so every block the case's memory covers is
// invalidated and the run includes Jit64's compilation), then `repeat` warm runs (the MemInits re-applied without
// invalidating code, registers reloaded, compiled blocks kept). Only the engine's run loop is timed (Jit64::Run /
// the interpreter loop), not memory setup. `consistent` is false when a warm run's final state or memory differs
// from the cold run's.
struct BenchRun {
    Result result;  // the cold run's
    uint64_t coldNs = 0;
    std::vector<uint64_t> warmNs;
    bool consistent = true;
};
BenchRun DolphinBench(const Case& c, Engine engine, int repeat);

// Description of the effective configuration (for logs / reports).
std::string DolphinConfigSummary();

}  // namespace oracle
