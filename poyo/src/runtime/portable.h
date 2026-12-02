// Poyo runtime: relocatable compiled regions that background precompile workers compile into a scratch arena,
// stage in RAM until first execution, and install into the engine's executable arena.
#pragma once

#include "backend/backend.h"
#include "ir/ir.h"
#include "mem/bus.h"
#include "mem/exec_memory.h"

#include <cstdint>
#include <string>
#include <vector>

namespace poyo::rt {

struct StagedCode {
    std::vector<uint8_t> bytes;
    std::vector<uint8_t> coldBytes;
    std::vector<backend::Reloc> relocs;
    uint32_t scratchValidity = 0;  // data-arena offset of the validity byte in the worker's scratch arena
};

// Where a staged region is to be placed in the engine's executable arena.
struct Placement {
    ExecMemory* exec = nullptr;
    backend::StubOffsets stubs;
    uint32_t validity = 0;  // data-arena offset of the region's validity byte
    uint32_t (*linkSlot)(void* user, uint32_t canon) noexcept = nullptr;
    void* linkSlotUser = nullptr;
};

// Allocates hot (and optional cold) space in `at.exec`, copies `code`, patches all position-dependent relocations
// for `at`, and publishes the code. False on arena exhaustion (*full = true) or invalid/out-of-reach relocation.
bool Place(const StagedCode& code, const Placement& at, uint32_t* offset, bool* full,
           std::string* why = nullptr, uint32_t* coldOffset = nullptr) noexcept;

// One worker-compiled region staged in RAM until first execution.
struct RegionRecord {
    uint32_t entryPc = 0;
    std::vector<ir::CodeRange> code;  // Function::code (guest pcs as decoded, ascending, word aligned)
    uint64_t codeHash = 0;            // 128-bit double-seeded hash of guest code words across `code`
    uint64_t codeHash2 = 0;
    // GQR / SDA values the code assumes (ir::Function::gqrMask / sdaMask): usable only while the engine assumes the
    // same values (runtime/gqr.h).
    uint8_t gqrMask = 0;
    uint32_t gqrAssumed[8] = {};
    uint8_t sdaMask = 0;
    uint32_t sdaAssumed[2] = {};
    uint8_t unspecGqrMask = 0;  // GQRs read unspecialized when compiled (skipped once those GQRs become known)
    uint8_t unspecSdaMask = 0;  // r2/r13 read unspecialized when compiled (skipped once r2/r13 initialize)
    StagedCode native;
};

inline constexpr uint64_t kRecordHashSeed2 = 0x9E3779B97F4A7C15ull;
// 64-bit hash of the raw guest words across `code` (used with two seeds for compact in-memory staged validation).
uint64_t HashRecordWords(const Bus& bus, const std::vector<ir::CodeRange>& code, uint64_t seed = 0) noexcept;
// Same hash computed from host-order big-endian-decoded word vector.
uint64_t HashHostWords(const std::vector<uint32_t>& words, uint64_t seed = 0) noexcept;
// Whether the guest words `r` was compiled from are what `bus` holds now (and the entry word is among them).
bool RecordMatches(const Bus& bus, const RegionRecord& r) noexcept;

}  // namespace poyo::rt
