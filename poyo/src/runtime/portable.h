// Poyo runtime: position-independent ("portable") compiled regions, the unit the disk cache stores and the
// precompile workers hand to the engine.
//
// A backend emits a region at some code-arena offset of some ExecMemory and reports every position-dependent field
// as a backend::Reloc (backend.h). MakePortable turns that into bytes with every such field zeroed plus a list of
// PortableRelocs naming what each field refers to in placement-independent terms:
//   Stub      a code-arena offset below StubOffsets::end (the stubs land at the same offsets in every arena: they are
//             the first code EmitStubs writes into an empty arena)
//   Validity  the region's own validity byte (data arena; a fresh one is allocated wherever the region is placed)
//   Const     the backend's constants, as an offset from StubOffsets::constData
//   Symbol    a host function, as an index into HostSymbols (the runtime's table of every C entry point compiled
//             code may call, built from thunks.h / jit_abi.h, so it does not depend on backend symbol numbering)
// Anything else (a data-arena reference outside the constants and the validity byte, a code reference past the stubs,
// an absolute value that is not a known host function) makes the region non-portable: it is then neither persisted
// nor transferred, only run where it was compiled. MakePortable re-applies its own relocations to the original
// placement and requires the original bytes back, so a misread relocation is caught there, not at run time.
//
// Place does the inverse into the engine's arena: AllocCode, copy, patch, Publish.
#pragma once

#include "backend/backend.h"
#include "frontend/frontend.h"
#include "ir/ir.h"
#include "mem/bus.h"
#include "mem/exec_memory.h"

#include <cstdint>
#include <string>
#include <vector>

namespace poyo::rt {

// The host functions compiled code may reference by absolute address (thread-safe, built once).
class HostSymbols {
public:
    static constexpr uint32_t kNone = 0xFFFFFFFFu;
    static const HostSymbols& Get() noexcept;
    uint32_t Find(uint64_t address) const noexcept;  // kNone when unknown
    uint64_t Address(uint32_t id) const noexcept { return id < byId_.size() ? byId_[id] : 0; }
    uint32_t size() const noexcept { return static_cast<uint32_t>(byId_.size()); }
    uint64_t fingerprint() const noexcept { return fingerprint_; }  // the table's shape (not its addresses)

private:
    HostSymbols() noexcept;
    std::vector<uint64_t> byId_;
    std::vector<std::pair<uint64_t, uint32_t>> sorted_;  // (address, first id with it)
    uint64_t fingerprint_ = 0;
};

enum class PKind : uint8_t {
    X64Rel32 = 1,  // 4-byte field = target address - (code address of `next`)
    X64Abs64 = 2,  // 8-byte absolute address
    A64Adrp = 3,   // ADRP at offset, ADD / LDRB with the low 12 bits at offset + 4
    A64B26 = 4,    // B / BL imm26 at offset
    A64Abs64 = 5,  // MOVZ + 3 MOVK (imm16 at bits 5..20) at offset
};
enum class PClass : uint8_t {
    Stub = 1,
    Validity = 2,
    Const = 3,
    Symbol = 4,
    LinkSlot = 5,
    ColdCode = 6,
    HotCode = 7,
    PromoteCounter = 8,
};

struct PortableReloc {
    uint32_t offset = 0;  // field position from the start of the region's hot (or cold) code
    PKind kind = PKind::X64Rel32;
    PClass cls = PClass::Stub;
    uint32_t target = 0;  // Stub: code offset; Const: offset from constData; Symbol: HostSymbols id; Cold/HotCode: rel
    int32_t next = 0;     // X64Rel32: offset in the owning buffer of the end of the instruction
    bool inCold = false;  // true: relocation applies inside PortableCode::coldBytes
};

struct PortableCode {
    std::vector<uint8_t> bytes;
    std::vector<uint8_t> coldBytes;
    std::vector<PortableReloc> relocs;
};

// Where a region is (or is to be) placed.
struct Placement {
    ExecMemory* exec = nullptr;
    backend::StubOffsets stubs;
    uint32_t validity = 0;  // data-arena offset of the region's validity byte
    uint32_t (*linkSlot)(void* user, uint32_t canon) noexcept = nullptr;
    void* linkSlotUser = nullptr;
    Tier tier = Tier::Baseline;   // Dragoon: place hot code in ExecMemory::AllocDragoon
    uint32_t promoteCounter = 0;  // data-arena offset of Baseline entry countdown (0 = none)
};

// Field width in bytes of a relocation kind (0: not a kind of this host).
uint32_t PKindWidth(PKind k) noexcept;

// Code emitted at `code.offset` of `at.exec` with validity byte `at.validity` -> portable form. False (and *why)
// when the region refers to something placement cannot reproduce.
bool MakePortable(const backend::CompiledCode& code, const Placement& at, PortableCode& out,
                  std::string* why = nullptr) noexcept;
// Copies the code into `at.exec` (AllocCode; *offset = its code offset) and patches it for that placement. False on a
// full arena (*full = true) or a relocation out of reach / invalid for this arena (*full = false).
bool Place(const PortableCode& code, const Placement& at, uint32_t* offset, bool* full,
           std::string* why = nullptr, uint32_t* coldOffset = nullptr) noexcept;

// One region as the disk cache stores it.
struct RegionRecord {
    uint32_t entryPc = 0;
    uint64_t requestHash = 0;  // content hash under the options the runtime asked for (frontend::RegionOptions{})
    uint64_t contentHash = 0;  // content hash under `options` (after any shrink)
    frontend::RegionOptions options;
    std::vector<ir::CodeRange> code;  // Function::code (guest pcs as decoded, ascending, word aligned)
    std::vector<uint32_t> words;      // the decoded words of `code`, range by range
    // GQR values the code assumes (ir::Function::gqrMask / gqrAssumed): the record is usable only while the engine
    // assumes the same values (runtime/gqr.h). When gqrMask != 0, requestHash has GqrRequestHash folded in, so records
    // of one region under different assumptions are distinct cache entries.
    uint8_t gqrMask = 0;
    uint32_t gqrAssumed[8] = {};
    uint8_t sdaMask = 0;
    uint32_t sdaAssumed[2] = {};
    Tier tier = Tier::Baseline;
    bool hasLoop = false;
    uint8_t unspecGqrMask = 0;  // in-memory only (not serialized): GQRs read unspecialized at Precompile time
    uint8_t unspecSdaMask = 0;  // in-memory only (not serialized): r2/r13 read unspecialized at Precompile time
    PortableCode native;
};

// The requestHash of a region compiled under GQR / SDA / Dragoon assumptions: distinct cache entries.
uint64_t GqrRequestHash(uint64_t requestHash, uint8_t mask, const uint32_t* values) noexcept;
uint64_t DragoonRequestHash(uint64_t requestHash, uint8_t sdaMask, const uint32_t* sdaValues) noexcept;

// Record body (little-endian, versioned by the cache directory's fingerprint). Parse validates every count, size
// and field against the body's length and the host's relocation kinds; it never reads out of bounds.
void SerializeRecord(const RegionRecord& r, std::vector<uint8_t>& out);
bool ParseRecord(const uint8_t* data, size_t size, RegionRecord& out) noexcept;
// Cheap key read from a body without a full parse.
bool PeekRecordKey(const uint8_t* data, size_t size, uint32_t* entryPc, uint64_t* requestHash) noexcept;

// Whether the guest words `r` was compiled from are what `bus` holds now (and the entry word is among them).
bool RecordMatches(const Bus& bus, const RegionRecord& r) noexcept;
// Reads the words of `code` (ascending ranges) from the bus.
void ReadWords(const Bus& bus, const std::vector<ir::CodeRange>& code, std::vector<uint32_t>& out);

}  // namespace poyo::rt
