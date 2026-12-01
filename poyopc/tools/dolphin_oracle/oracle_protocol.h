// SPDX-License-Identifier: GPL-2.0-or-later
//
// PoyoPC Dolphin oracle: the case / result file format.
//
// Header-only and dependency-free (C++20 standard library only) so that both the oracle (which links
// Brawl Online's Dolphin) and PoyoPC-side tools (which must not) can include it.
//
// All integers are little-endian and stored as the host writes them (x86-64 and AArch64 hosts are
// little-endian). Floating-point registers are carried as raw IEEE double bit patterns, two per
// register (Dolphin's ps0 / ps1), never as C++ doubles.
//
// Case file:
//   FileHeader { magic = kCaseMagic, version, count, reserved }
//   count x CaseRecord:
//     u32 recordBytes            (bytes of this record after this field)
//     CaseFixed                  (fixed part, see below)
//     char name[nameLen]         (UTF-8, not NUL-terminated, padded to 4 bytes)
//     u32 code[numCode]          (instruction words, placed at `start`)
//     numMemInit x { u32 address; u32 length; u8 bytes[length]; padding to 4 }
//     numMemRead x { u32 address; u32 length }
//
// Result file:
//   FileHeader { magic = kResultMagic, version, count, engine }
//   count x ResultRecord:
//     u32 recordBytes
//     ResultFixed
//     numMemRead x { u32 address; u32 length; u8 bytes[length]; padding to 4 }
//
// Execution model the oracle implements (and a PoyoPC replayer must mirror):
//   - Memory: Wii layout, MEM1 at guest 0x80000000 (cached) / 0xC0000000 (uncached), MEM2 at
//     0x90000000 / 0xD0000000. Before each case the oracle zeroes the case's code window, every
//     MemInit / MemRead range of the previous case, and the default data window
//     [kDataBase, kDataBase + kDataSize); then applies the MemInits, then writes the code words.
//   - Registers: every field of `init` is loaded (CR from the packed 32-bit word, XER packed,
//     FPSCR including RN/NI, MSR as given; the generator uses kDefaultMsr). Unlisted SPRs keep the
//     Wii BS2 values (HID2 = PSE|WPE|LSQE, HID0/HID4 as Dolphin's BS2 emulation sets them).
//   - End: the case runs until pc == endPc (status Ok), an exception is taken (status Exception, pc
//     is the vector and srr0/srr1 are reported), or maxInstructions instructions have run (status
//     Timeout). Under Jit64 the instruction budget is approximate (cycle based), see README.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace oracle {

inline constexpr uint32_t kCaseMagic = 0x31434F50;    // "POC1"
inline constexpr uint32_t kResultMagic = 0x31524F50;  // "POR1"
inline constexpr uint32_t kVersion = 1;

// Default placement used by the generator (the format allows any start address in MEM1/MEM2).
inline constexpr uint32_t kDefaultStart = 0x80003000;
inline constexpr uint32_t kMaxCodeWords = 1024;        // code window is 4 KiB from `start`
inline constexpr uint32_t kDataBase = 0x80100000;      // default scratch data window (zeroed per case)
inline constexpr uint32_t kDataSize = 0x00010000;
inline constexpr uint32_t kMem2DataBase = 0x90100000;  // second data window in MEM2 (zeroed per case)
inline constexpr uint32_t kDefaultMsr = 0x00002032;    // FP | IR | DR | RI, as Dolphin's BS2 emulation

enum class Engine : uint32_t { Jit64 = 1, Interpreter = 2, PoyoInterp = 3 };

enum class Status : uint32_t {
    Ok = 0,         // reached endPc
    Exception = 1,  // took an exception (pc = vector, srr0/srr1 valid)
    Timeout = 2,    // budget exhausted before endPc
    Skipped = 3,    // the oracle refused the case (bad addresses, too much code, ...)
    Aborted = 4,    // Dolphin hit an unknown instruction (its alert path); the state is not meaningful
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

// Architectural register state. Fixed layout (static_asserts below) so files are stable.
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
static_assert(sizeof(RegState) == 4 * (32 + 6 + 8 + 3 + 5) + 32 * 16);
static_assert(offsetof(RegState, fpr) % 8 == 0);

struct CaseFixed {
    uint32_t id;
    uint32_t start;            // address of code[0]
    uint32_t endPc;            // 0 = start + 4 * numCode
    uint32_t maxInstructions;  // 0 = default (100000)
    uint32_t numCode;
    uint32_t numMemInit;
    uint32_t numMemRead;
    uint32_t nameLen;
    uint32_t flags;            // reserved, 0
    uint32_t reserved[3];
    RegState init;
};

struct ResultFixed {
    uint32_t id;
    Status status;
    uint32_t numMemRead;
    uint32_t instructions;  // interpreter: exact count; Jit64: 0 (unknown)
    uint32_t alerts;        // Dolphin panic alerts / asserts raised during the case (answered "ignore")
    uint32_t reserved[3];
    RegState state;
};

struct FileHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t count;
    uint32_t extra;  // results: Engine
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

// ---- Serialization ------------------------------------------------------------------------------

namespace detail {
inline void Put(std::vector<uint8_t>& out, const void* p, size_t n) {
    const auto* b = static_cast<const uint8_t*>(p);
    out.insert(out.end(), b, b + n);
}
inline void Put32(std::vector<uint8_t>& out, uint32_t v) { Put(out, &v, 4); }
inline void Pad4(std::vector<uint8_t>& out) {
    while (out.size() % 4 != 0) out.push_back(0);
}

struct Reader {
    const uint8_t* p;
    const uint8_t* end;
    bool ok = true;
    bool Get(void* dst, size_t n) {
        if (!ok || static_cast<size_t>(end - p) < n) return ok = false;
        std::memcpy(dst, p, n);
        p += n;
        return true;
    }
    uint32_t Get32() {
        uint32_t v = 0;
        Get(&v, 4);
        return v;
    }
    void Skip(size_t n) {
        if (!ok || static_cast<size_t>(end - p) < n) {
            ok = false;
            return;
        }
        p += n;
    }
    void Align4(const uint8_t* base) {
        const size_t off = static_cast<size_t>(p - base);
        Skip((4 - off % 4) % 4);
    }
};
}  // namespace detail

inline void SerializeCase(std::vector<uint8_t>& out, const Case& c) {
    using namespace detail;
    const size_t sizePos = out.size();
    Put32(out, 0);
    const size_t begin = out.size();
    CaseFixed f{};
    f.id = c.id;
    f.start = c.start;
    f.endPc = c.endPc;
    f.maxInstructions = c.maxInstructions;
    f.numCode = static_cast<uint32_t>(c.code.size());
    f.numMemInit = static_cast<uint32_t>(c.memInit.size());
    f.numMemRead = static_cast<uint32_t>(c.memRead.size());
    f.nameLen = static_cast<uint32_t>(c.name.size());
    f.init = c.init;
    Put(out, &f, sizeof(f));
    Put(out, c.name.data(), c.name.size());
    Pad4(out);
    Put(out, c.code.data(), c.code.size() * 4);
    for (const MemInit& m : c.memInit) {
        Put32(out, m.address);
        Put32(out, static_cast<uint32_t>(m.bytes.size()));
        Put(out, m.bytes.data(), m.bytes.size());
        Pad4(out);
    }
    for (const MemRange& r : c.memRead) {
        Put32(out, r.address);
        Put32(out, r.length);
    }
    const uint32_t bytes = static_cast<uint32_t>(out.size() - begin);
    std::memcpy(out.data() + sizePos, &bytes, 4);
}

inline void SerializeResult(std::vector<uint8_t>& out, const Result& r) {
    using namespace detail;
    const size_t sizePos = out.size();
    Put32(out, 0);
    const size_t begin = out.size();
    ResultFixed f{};
    f.id = r.id;
    f.status = r.status;
    f.numMemRead = static_cast<uint32_t>(r.mem.size());
    f.instructions = r.instructions;
    f.alerts = r.alerts;
    f.state = r.state;
    Put(out, &f, sizeof(f));
    for (const MemDump& m : r.mem) {
        Put32(out, m.address);
        Put32(out, static_cast<uint32_t>(m.bytes.size()));
        Put(out, m.bytes.data(), m.bytes.size());
        Pad4(out);
    }
    const uint32_t bytes = static_cast<uint32_t>(out.size() - begin);
    std::memcpy(out.data() + sizePos, &bytes, 4);
}

// Parses a whole case file image. Returns false on a malformed file.
inline bool ParseCases(const std::vector<uint8_t>& file, std::vector<Case>& cases) {
    using namespace detail;
    Reader rd{file.data(), file.data() + file.size()};
    FileHeader h{};
    if (!rd.Get(&h, sizeof(h)) || h.magic != kCaseMagic || h.version != kVersion) return false;
    cases.clear();
    cases.reserve(h.count);
    for (uint32_t i = 0; i < h.count; ++i) {
        const uint32_t bytes = rd.Get32();
        if (!rd.ok || static_cast<size_t>(rd.end - rd.p) < bytes) return false;
        Reader rec{rd.p, rd.p + bytes};
        const uint8_t* base = rd.p;
        CaseFixed f{};
        if (!rec.Get(&f, sizeof(f))) return false;
        Case c;
        c.id = f.id;
        c.start = f.start;
        c.endPc = f.endPc;
        c.maxInstructions = f.maxInstructions;
        c.init = f.init;
        c.name.resize(f.nameLen);
        rec.Get(c.name.data(), f.nameLen);
        rec.Align4(base);
        if (f.numCode > (bytes / 4)) return false;
        c.code.resize(f.numCode);
        rec.Get(c.code.data(), f.numCode * 4);
        for (uint32_t k = 0; k < f.numMemInit && rec.ok; ++k) {
            MemInit m;
            m.address = rec.Get32();
            const uint32_t len = rec.Get32();
            if (!rec.ok || len > bytes) return false;
            m.bytes.resize(len);
            rec.Get(m.bytes.data(), len);
            rec.Align4(base);
            c.memInit.push_back(std::move(m));
        }
        for (uint32_t k = 0; k < f.numMemRead && rec.ok; ++k) {
            MemRange r;
            r.address = rec.Get32();
            r.length = rec.Get32();
            c.memRead.push_back(r);
        }
        if (!rec.ok) return false;
        cases.push_back(std::move(c));
        rd.p += bytes;
    }
    return true;
}

inline bool ParseResults(const std::vector<uint8_t>& file, std::vector<Result>& results, Engine* engine = nullptr) {
    using namespace detail;
    Reader rd{file.data(), file.data() + file.size()};
    FileHeader h{};
    if (!rd.Get(&h, sizeof(h)) || h.magic != kResultMagic || h.version != kVersion) return false;
    if (engine) *engine = static_cast<Engine>(h.extra);
    results.clear();
    results.reserve(h.count);
    for (uint32_t i = 0; i < h.count; ++i) {
        const uint32_t bytes = rd.Get32();
        if (!rd.ok || static_cast<size_t>(rd.end - rd.p) < bytes) return false;
        Reader rec{rd.p, rd.p + bytes};
        const uint8_t* base = rd.p;
        ResultFixed f{};
        if (!rec.Get(&f, sizeof(f))) return false;
        Result r;
        r.id = f.id;
        r.status = f.status;
        r.instructions = f.instructions;
        r.alerts = f.alerts;
        r.state = f.state;
        for (uint32_t k = 0; k < f.numMemRead && rec.ok; ++k) {
            MemDump m;
            m.address = rec.Get32();
            const uint32_t len = rec.Get32();
            if (!rec.ok || len > bytes) return false;
            m.bytes.resize(len);
            rec.Get(m.bytes.data(), len);
            rec.Align4(base);
            r.mem.push_back(std::move(m));
        }
        if (!rec.ok) return false;
        results.push_back(std::move(r));
        rd.p += bytes;
    }
    return true;
}

inline std::vector<uint8_t> BuildCaseFile(const std::vector<Case>& cases) {
    std::vector<uint8_t> out;
    FileHeader h{kCaseMagic, kVersion, static_cast<uint32_t>(cases.size()), 0};
    detail::Put(out, &h, sizeof(h));
    for (const Case& c : cases) SerializeCase(out, c);
    return out;
}

inline std::vector<uint8_t> BuildResultFile(const std::vector<Result>& results, Engine engine) {
    std::vector<uint8_t> out;
    FileHeader h{kResultMagic, kVersion, static_cast<uint32_t>(results.size()), static_cast<uint32_t>(engine)};
    detail::Put(out, &h, sizeof(h));
    for (const Result& r : results) SerializeResult(out, r);
    return out;
}

inline bool ReadFile(const char* path, std::vector<uint8_t>& out) {
    std::FILE* f = std::fopen(path, "rb");
    if (!f) return false;
    out.clear();
    uint8_t buf[65536];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) out.insert(out.end(), buf, buf + n);
    std::fclose(f);
    return true;
}

inline bool WriteFile(const char* path, const std::vector<uint8_t>& data) {
    std::FILE* f = std::fopen(path, "wb");
    if (!f) return false;
    const bool ok = std::fwrite(data.data(), 1, data.size(), f) == data.size();
    return std::fclose(f) == 0 && ok;
}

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
