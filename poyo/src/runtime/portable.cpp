// Poyo runtime: portable regions (portable.h): the host symbol table, normalization of emitted code, placement,
// and the record body format.
#include "runtime/portable.h"

#include "backend/common/thunks.h"
#include "base/base.h"
#include "base/hash.h"
#include "runtime/jit_abi.h"

#include <algorithm>
#include <cstring>

namespace poyo::rt {

// ---------------------------------------------------------------------------------------------------------------
// Host symbols

namespace {

template <typename Fn>
uint64_t Addr(Fn* fn) noexcept {
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(fn));
}

}  // namespace

HostSymbols::HostSymbols() noexcept {
    // Fixed order: ids are what records store. Appending is fine (the fingerprint changes with the shape anyway).
    const uint64_t fixed[] = {
        Addr(&PoyoRtLookup),
        Addr(&PoyoRtHook),
        Addr(&PoyoThunkCmpF),
        Addr(&PoyoThunkSingleToDouble),
        Addr(&PoyoThunkDoubleToSingle),
        Addr(&PoyoThunkPsqLoad),
        Addr(&PoyoThunkPsqStore),
        Addr(&PoyoThunkSlowStore),
        Addr(&PoyoThunkDcbz),
        Addr(&PoyoThunkInvalidate),
        Addr(&PoyoThunkInterp),
        Addr(&PoyoThunkHelper),
        Addr(&PoyoThunkSyncFpEnv),
        Addr(&PoyoThunkPsqUnpackF64),
        Addr(&PoyoThunkPsqUnpackF32),
        Addr(&PoyoThunkPsqPackF64),
        Addr(&PoyoThunkPsqPackF32),
    };
    for (uint64_t a : fixed) byId_.push_back(a);
    const uint32_t ops = static_cast<uint32_t>(ir::Op::Count);
    for (uint32_t i = 0; i < ops; ++i) {
        const auto op = static_cast<ir::Op>(i);
        byId_.push_back(Addr(backend::F64ThunkFor(op)));
        byId_.push_back(Addr(backend::PairThunkFor(op)));
        byId_.push_back(Addr(backend::PairCmpThunkFor(op)));
    }
    Hasher h(0x53594D424F4C5331ull);  // "SYMBOLS1"
    h.Add32(static_cast<uint32_t>(byId_.size()));
    h.Add32(ops);
    for (uint32_t id = 0; id < byId_.size(); ++id) {
        h.Add32(byId_[id] != 0);
        if (byId_[id] != 0) sorted_.push_back({byId_[id], id});
    }
    fingerprint_ = h.Finish();
    std::sort(sorted_.begin(), sorted_.end());
    // Keep the first id of each address (functions shared by several ops map back to one id).
    sorted_.erase(std::unique(sorted_.begin(), sorted_.end(),
                              [](const auto& a, const auto& b) { return a.first == b.first; }),
                  sorted_.end());
}

const HostSymbols& HostSymbols::Get() noexcept {
    static const HostSymbols table;
    return table;
}

uint32_t HostSymbols::Find(uint64_t address) const noexcept {
    if (address == 0) return kNone;
    auto it = std::lower_bound(sorted_.begin(), sorted_.end(), std::pair<uint64_t, uint32_t>{address, 0});
    return it != sorted_.end() && it->first == address ? it->second : kNone;
}

// ---------------------------------------------------------------------------------------------------------------
// Relocation

namespace {

uint32_t Get32(const uint8_t* p) noexcept {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}
void Put32(uint8_t* p, uint32_t v) noexcept { std::memcpy(p, &v, 4); }
uint64_t Get64(const uint8_t* p) noexcept {
    uint64_t v;
    std::memcpy(&v, p, 8);
    return v;
}
void Put64(uint8_t* p, uint64_t v) noexcept { std::memcpy(p, &v, 8); }

constexpr uint32_t kAdrpMask = (3u << 29) | (0x7FFFFu << 5);
constexpr uint32_t kImm12Mask = 0xFFFu << 10;
constexpr uint32_t kImm26Mask = 0x03FFFFFFu;
constexpr uint32_t kImm16Mask = 0xFFFFu << 5;

bool Fail(std::string* why, const char* text) noexcept {
    if (why) *why = text;
    return false;
}

#if POYO_HOST_X64
constexpr bool kX64 = true;
#else
constexpr bool kX64 = false;
#endif

// Writes every relocated field of `hotBytes` / `coldBytes` for code placed at `hotOffset` / `coldOffset`.
bool Apply(uint8_t* hotBytes, uint32_t hotSize, uint8_t* coldBytes, uint32_t coldSize,
           const std::vector<PortableReloc>& relocs, const Placement& at, uint32_t hotOffset, uint32_t coldOffset,
           std::string* why, bool* full = nullptr) noexcept {
    const ExecMemory& ex = *at.exec;
    const int64_t rx = static_cast<int64_t>(reinterpret_cast<intptr_t>(ex.codeBase()));
    const int64_t data = static_cast<int64_t>(reinterpret_cast<intptr_t>(ex.dataBase()));
    const HostSymbols& syms = HostSymbols::Get();
    for (const PortableReloc& r : relocs) {
        if (r.inCold && coldSize == 0) return Fail(why, "cold relocation without cold bytes");
        uint8_t* bytes = r.inCold ? coldBytes : hotBytes;
        const uint32_t size = r.inCold ? coldSize : hotSize;
        const uint32_t offset = r.inCold ? coldOffset : hotOffset;
        const uint32_t width = PKindWidth(r.kind);
        if (width == 0 || r.offset > size || size - r.offset < width) return Fail(why, "relocation out of the code");
        // The target as a host address (data / code) or value.
        int64_t target = 0;
        switch (r.cls) {
            case PClass::Stub:
                if (r.target >= at.stubs.end) return Fail(why, "stub target past the stubs");
                target = rx + r.target;
                break;
            case PClass::Validity: target = data + at.validity; break;
            case PClass::Const:
                if (r.target >= at.stubs.dataEnd - at.stubs.constData) return Fail(why, "constant past the constants");
                target = data + at.stubs.constData + r.target;
                break;
            case PClass::Symbol:
                target = static_cast<int64_t>(syms.Address(r.target));
                if (target == 0) return Fail(why, "unknown host symbol");
                break;
            case PClass::LinkSlot: {
                if (!at.linkSlot) return Fail(why, "link slot callback missing");
                if (r.target >= layout::kWindowSize || (r.target & 3u) != 0 || guest::Canonical(r.target) != r.target)
                    return Fail(why, "bad link slot target");
                const uint32_t slot = at.linkSlot(at.linkSlotUser, r.target);
                if (slot == ExecMemory::kNoSpace) {
                    if (full) *full = true;
                    return Fail(why, "data arena full");
                }
                target = data + slot;
                break;
            }
            case PClass::ColdCode:
                if (coldSize == 0 || r.target > coldSize) return Fail(why, "cold target out of cold bytes");
                target = rx + coldOffset + r.target;
                break;
            case PClass::HotCode:
                if (r.target > hotSize) return Fail(why, "hot target out of hot bytes");
                target = rx + hotOffset + r.target;
                break;
            case PClass::PromoteCounter:
                if (at.promoteCounter == 0) return Fail(why, "promote counter missing");
                target = data + at.promoteCounter;
                break;
            default: return Fail(why, "bad relocation class");
        }
        uint8_t* f = bytes + r.offset;
        const int64_t here = rx + offset + r.offset;
        switch (r.kind) {
            case PKind::X64Rel32: {
                if (r.cls == PClass::Symbol) return Fail(why, "rel32 to a symbol");
                if (static_cast<int64_t>(r.next) < static_cast<int64_t>(r.offset) + 4 ||
                    static_cast<uint32_t>(r.next) > size)
                    return Fail(why, "rel32 origin outside the code");
                const int64_t d = target - (rx + offset + r.next);
                if (d != static_cast<int32_t>(d)) return Fail(why, "rel32 out of reach");
                Put32(f, static_cast<uint32_t>(static_cast<int32_t>(d)));
                break;
            }
            case PKind::X64Abs64:
                if (r.cls != PClass::Symbol) return Fail(why, "abs64 of a non-symbol");
                Put64(f, static_cast<uint64_t>(target));
                break;
            case PKind::A64Adrp: {
                if (r.offset & 3u) return Fail(why, "unaligned AArch64 relocation");
                if (r.cls != PClass::Validity && r.cls != PClass::Const && r.cls != PClass::PromoteCounter)
                    return Fail(why, "adrp to code");
                const int64_t pages = (target >> 12) - (here >> 12);
                if (pages < -(int64_t{1} << 20) || pages >= (int64_t{1} << 20)) return Fail(why, "adrp out of reach");
                const uint32_t v = static_cast<uint32_t>(pages);
                Put32(f, (Get32(f) & ~kAdrpMask) | ((v & 3u) << 29) | (((v >> 2) & 0x7FFFFu) << 5));
                Put32(f + 4, (Get32(f + 4) & ~kImm12Mask) | (static_cast<uint32_t>(target & 0xFFF) << 10));
                break;
            }
            case PKind::A64B26: {
                if (r.offset & 3u) return Fail(why, "unaligned AArch64 relocation");
                if (r.cls != PClass::Stub) return Fail(why, "branch to a non-stub");
                const int64_t delta = target - here;
                if ((delta & 3) || delta < -(int64_t{1} << 27) || delta >= (int64_t{1} << 27))
                    return Fail(why, "branch out of reach");
                Put32(f, (Get32(f) & ~kImm26Mask) | (static_cast<uint32_t>(delta >> 2) & kImm26Mask));
                break;
            }
            case PKind::A64Abs64: {
                if (r.offset & 3u) return Fail(why, "unaligned AArch64 relocation");
                if (r.cls != PClass::Symbol) return Fail(why, "abs64 of a non-symbol");
                const uint64_t v = static_cast<uint64_t>(target);
                for (int k = 0; k < 4; ++k) {
                    uint8_t* w = f + 4 * k;
                    Put32(w, (Get32(w) & ~kImm16Mask) | (static_cast<uint32_t>((v >> (16 * k)) & 0xFFFF) << 5));
                }
                break;
            }
        }
    }
    return true;
}

// The class of a data-arena offset referenced by a region placed with `at`.
bool DataClass(uint32_t dataOffset, const Placement& at, PortableReloc& p) noexcept {
    if (dataOffset == at.validity) {
        p.cls = PClass::Validity;
        p.target = 0;
        return true;
    }
    if (at.promoteCounter != 0 && dataOffset == at.promoteCounter) {
        p.cls = PClass::PromoteCounter;
        p.target = 0;
        return true;
    }
    if (dataOffset >= at.stubs.constData && dataOffset < at.stubs.dataEnd) {
        p.cls = PClass::Const;
        p.target = dataOffset - at.stubs.constData;
        return true;
    }
    return false;
}

}  // namespace

uint32_t PKindWidth(PKind k) noexcept {
    switch (k) {
        case PKind::X64Rel32: return kX64 ? 4 : 0;
        case PKind::X64Abs64: return kX64 ? 8 : 0;
        case PKind::A64Adrp: return kX64 ? 0 : 8;
        case PKind::A64B26: return kX64 ? 0 : 4;
        case PKind::A64Abs64: return kX64 ? 0 : 16;
    }
    return 0;
}

bool MakePortable(const backend::CompiledCode& code, const Placement& at, PortableCode& out,
                  std::string* why) noexcept {
    const ExecMemory& ex = *at.exec;
    const uint8_t* hotSrc = ex.Executable(code.offset);
    const uint8_t* coldSrc = code.coldSize > 0 ? ex.Executable(code.coldOffset) : nullptr;
    out.bytes.assign(hotSrc, hotSrc + code.size);
    if (code.coldSize > 0)
        out.coldBytes.assign(coldSrc, coldSrc + code.coldSize);
    else
        out.coldBytes.clear();
    out.relocs.clear();
    out.relocs.reserve(code.relocs.size());
    const HostSymbols& syms = HostSymbols::Get();
    const int64_t rx = static_cast<int64_t>(reinterpret_cast<intptr_t>(ex.codeBase()));
    const int64_t data = static_cast<int64_t>(reinterpret_cast<intptr_t>(ex.dataBase()));
    for (const backend::Reloc& r : code.relocs) {
        if (r.cold && code.coldSize == 0) return Fail(why, "cold relocation without cold bytes");
        const uint8_t* src = r.cold ? coldSrc : hotSrc;
        uint8_t* dst = r.cold ? out.coldBytes.data() : out.bytes.data();
        const uint32_t bufSize = r.cold ? code.coldSize : code.size;
        const uint32_t bufOff = r.cold ? code.coldOffset : code.offset;
        PortableReloc p;
        p.offset = r.offset;
        p.inCold = r.cold;
        switch (r.kind) {
            case backend::RelocKind::CodeArenaRel32:
            case backend::RelocKind::DataArenaRel32: {
                if (!kX64) return Fail(why, "x86-64 relocation on another host");
                p.kind = PKind::X64Rel32;
                if (r.offset > bufSize || bufSize - r.offset < 4) return Fail(why, "relocation out of the code");
                const int64_t d = static_cast<int32_t>(Get32(src + r.offset));
                int64_t target;
                if (r.kind == backend::RelocKind::CodeArenaRel32) {
                    if (r.symbol >= at.stubs.end) return Fail(why, "code reference past the stubs");
                    p.cls = PClass::Stub;
                    p.target = r.symbol;
                    target = rx + r.symbol;
                } else {
                    if (!DataClass(r.symbol, at, p)) return Fail(why, "data reference outside constants / validity");
                    target = data + r.symbol;
                }
                const int64_t next = target - d - (rx + bufOff);
                if (next < static_cast<int64_t>(r.offset) + 4 || next > bufSize)
                    return Fail(why, "rel32 origin outside the code");
                p.next = static_cast<int32_t>(next);
                Put32(dst + r.offset, 0);
                break;
            }
            case backend::RelocKind::LinkSlotRel32: {
                if (!kX64) return Fail(why, "x86-64 relocation on another host");
                if (!at.linkSlot) return Fail(why, "link slot callback missing");
                p.kind = PKind::X64Rel32;
                if (r.offset > bufSize || bufSize - r.offset < 4) return Fail(why, "relocation out of the code");
                const uint32_t slot = at.linkSlot(at.linkSlotUser, r.symbol);
                if (slot == ExecMemory::kNoSpace) return Fail(why, "link slot unavailable");
                const int64_t d = static_cast<int32_t>(Get32(src + r.offset));
                const int64_t target = data + slot;
                const int64_t next = target - d - (rx + bufOff);
                if (next < static_cast<int64_t>(r.offset) + 4 || next > bufSize)
                    return Fail(why, "rel32 origin outside the code");
                p.cls = PClass::LinkSlot;
                p.target = r.symbol;
                p.next = static_cast<int32_t>(next);
                Put32(dst + r.offset, 0);
                break;
            }
            case backend::RelocKind::HotToColdRel32: {
                if (!kX64) return Fail(why, "x86-64 relocation on another host");
                if (r.cold || code.coldSize == 0) return Fail(why, "hot-to-cold relocation invalid");
                p.kind = PKind::X64Rel32;
                if (r.offset > bufSize || bufSize - r.offset < 4) return Fail(why, "relocation out of the code");
                if (r.symbol > code.coldSize) return Fail(why, "cold target out of cold bytes");
                const int64_t d = static_cast<int32_t>(Get32(src + r.offset));
                const int64_t target = rx + code.coldOffset + r.symbol;
                const int64_t next = target - d - (rx + bufOff);
                if (next < static_cast<int64_t>(r.offset) + 4 || next > bufSize)
                    return Fail(why, "rel32 origin outside the code");
                p.cls = PClass::ColdCode;
                p.target = r.symbol;
                p.next = static_cast<int32_t>(next);
                Put32(dst + r.offset, 0);
                break;
            }
            case backend::RelocKind::ColdToHotRel32: {
                if (!kX64) return Fail(why, "x86-64 relocation on another host");
                if (!r.cold || code.coldSize == 0) return Fail(why, "cold-to-hot relocation invalid");
                p.kind = PKind::X64Rel32;
                if (r.offset > bufSize || bufSize - r.offset < 4) return Fail(why, "relocation out of the code");
                if (r.symbol > code.size) return Fail(why, "hot target out of hot bytes");
                const int64_t d = static_cast<int32_t>(Get32(src + r.offset));
                const int64_t target = rx + code.offset + r.symbol;
                const int64_t next = target - d - (rx + bufOff);
                if (next < static_cast<int64_t>(r.offset) + 4 || next > bufSize)
                    return Fail(why, "rel32 origin outside the code");
                p.cls = PClass::HotCode;
                p.target = r.symbol;
                p.next = static_cast<int32_t>(next);
                Put32(dst + r.offset, 0);
                break;
            }
            case backend::RelocKind::Abs64: {
                p.kind = kX64 ? PKind::X64Abs64 : PKind::A64Abs64;
                const uint32_t width = PKindWidth(p.kind);
                if (r.offset > bufSize || bufSize - r.offset < width) return Fail(why, "relocation out of the code");
                uint64_t value = 0;
                if (kX64) {
                    value = Get64(src + r.offset);
                    Put64(dst + r.offset, 0);
                } else {
                    for (int k = 0; k < 4; ++k) {
                        const uint32_t w = Get32(src + r.offset + 4 * k);
                        value |= uint64_t{(w >> 5) & 0xFFFF} << (16 * k);
                        Put32(dst + r.offset + 4 * k, w & ~kImm16Mask);
                    }
                }
                p.cls = PClass::Symbol;
                p.target = syms.Find(value);
                if (p.target == HostSymbols::kNone) return Fail(why, "absolute address of an unknown host function");
                break;
            }
            case backend::RelocKind::A64Adrp: {
                if (kX64) return Fail(why, "AArch64 relocation on another host");
                p.kind = PKind::A64Adrp;
                if (r.offset > bufSize || bufSize - r.offset < 8) return Fail(why, "relocation out of the code");
                if (!DataClass(r.symbol, at, p)) return Fail(why, "data reference outside constants / validity");
                uint8_t* f = dst + r.offset;
                Put32(f, Get32(f) & ~kAdrpMask);
                Put32(f + 4, Get32(f + 4) & ~kImm12Mask);
                break;
            }
            case backend::RelocKind::A64Branch26: {
                if (kX64) return Fail(why, "AArch64 relocation on another host");
                p.kind = PKind::A64B26;
                if (r.offset > bufSize || bufSize - r.offset < 4) return Fail(why, "relocation out of the code");
                if (r.symbol >= at.stubs.end) return Fail(why, "branch past the stubs");
                p.cls = PClass::Stub;
                p.target = r.symbol;
                uint8_t* f = dst + r.offset;
                Put32(f, Get32(f) & ~kImm26Mask);
                break;
            }
            default: return Fail(why, "unknown relocation kind");
        }
        out.relocs.push_back(p);
    }
    // Self-check: the relocations must reproduce the original bytes at the original placement.
    std::vector<uint8_t> checkHot = out.bytes;
    std::vector<uint8_t> checkCold = out.coldBytes;
    if (!Apply(checkHot.data(), code.size, checkCold.data(), code.coldSize, out.relocs, at, code.offset,
               code.coldOffset, why))
        return false;
    if (std::memcmp(checkHot.data(), hotSrc, code.size) != 0) return Fail(why, "relocations do not reproduce hot code");
    if (code.coldSize > 0 && std::memcmp(checkCold.data(), coldSrc, code.coldSize) != 0)
        return Fail(why, "relocations do not reproduce cold code");
    return true;
}

bool Place(const PortableCode& code, const Placement& at, uint32_t* offset, bool* full, std::string* why,
           uint32_t* coldOffset) noexcept {
    *full = false;
    const uint32_t size = static_cast<uint32_t>(code.bytes.size());
    const uint32_t coldSize = static_cast<uint32_t>(code.coldBytes.size());
    if (size == 0) return Fail(why, "empty code");
    std::vector<uint8_t> buf = code.bytes;
    std::vector<uint8_t> coldBuf = code.coldBytes;
    ExecMemory& ex = *at.exec;
    const uint32_t off = at.tier == Tier::Dragoon ? ex.AllocDragoon(size, 16) : ex.AllocCode(size, 16);
    if (off == ExecMemory::kNoSpace) {
        *full = true;
        return Fail(why, "code arena full");
    }
    uint32_t coldOff = 0;
    if (coldSize > 0) {
        coldOff = ex.AllocCold(coldSize, 16);
        if (coldOff == ExecMemory::kNoSpace) {
            *full = true;
            return Fail(why, "cold code arena full");
        }
    }
    // A failed patch leaves the allocated bytes unused (never published, reclaimed with the arena).
    if (!Apply(buf.data(), size, coldBuf.data(), coldSize, code.relocs, at, off, coldOff, why, full)) return false;
    ex.BeginWrite();
    std::memcpy(ex.Writable(off), buf.data(), size);
    if (coldSize > 0) std::memcpy(ex.Writable(coldOff), coldBuf.data(), coldSize);
    ex.Publish(off, size);
    if (coldSize > 0) ex.Publish(coldOff, coldSize);
    *offset = off;
    if (coldOffset) *coldOffset = coldOff;
    return true;
}

// ---------------------------------------------------------------------------------------------------------------
// Record bodies

namespace {

constexpr uint32_t kMaxWords = 1u << 20;
constexpr uint32_t kMaxCode = 64u << 20;
constexpr uint32_t kMaxRelocs = 1u << 22;
constexpr size_t kFixedBytes = 4 + 4 + 8 + 8 + 12 + 4 * 5;  // 60
// Record flags:
//   kFlagGqr:   the reserved word holds the GQR mask and 8 assumed GQR values follow the fixed part.
//   kFlagCold:  a uint32_t coldSize follows (after GQR if present), and padded cold bytes follow hot bytes.
//   kFlagSda:     3 uint32_t words (sdaMask, sdaAssumed[0], sdaAssumed[1]) follow coldSize (if present).
//   kFlagDragoon: region was compiled with the Dragoon (Tier 2) optimizing pipeline (placed in ExecMemory::AllocDragoon).
constexpr uint32_t kFlagGqr = 1;
constexpr uint32_t kFlagCold = 2;
constexpr uint32_t kFlagSda = 4;
constexpr uint32_t kFlagDragoon = 8;
constexpr uint32_t kFlagHasLoop = 16;
constexpr size_t kRelocBytes = 16;

class Writer {
public:
    explicit Writer(std::vector<uint8_t>& out) : out_(out) {}
    void U8(uint8_t v) { out_.push_back(v); }
    void U16(uint16_t v) {
        U8(static_cast<uint8_t>(v));
        U8(static_cast<uint8_t>(v >> 8));
    }
    void U32(uint32_t v) {
        for (int i = 0; i < 4; ++i) U8(static_cast<uint8_t>(v >> (8 * i)));
    }
    void U64(uint64_t v) {
        U32(static_cast<uint32_t>(v));
        U32(static_cast<uint32_t>(v >> 32));
    }
    void Bytes(const uint8_t* p, size_t n) { out_.insert(out_.end(), p, p + n); }

private:
    std::vector<uint8_t>& out_;
};

class Reader {
public:
    Reader(const uint8_t* p, size_t n) : p_(p), n_(n) {}
    bool Has(size_t k) const { return n_ - at_ >= k; }
    uint8_t U8() { return p_[at_++]; }
    uint16_t U16() {
        const uint16_t v = static_cast<uint16_t>(p_[at_] | (p_[at_ + 1] << 8));
        at_ += 2;
        return v;
    }
    uint32_t U32() {
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i) v |= uint32_t{p_[at_ + i]} << (8 * i);
        at_ += 4;
        return v;
    }
    uint64_t U64() {
        const uint64_t lo = U32();
        return lo | (uint64_t{U32()} << 32);
    }
    const uint8_t* Take(size_t k) {
        const uint8_t* q = p_ + at_;
        at_ += k;
        return q;
    }
    size_t left() const { return n_ - at_; }

private:
    const uint8_t* p_;
    size_t n_;
    size_t at_ = 0;
};

}  // namespace

void SerializeRecord(const RegionRecord& r, std::vector<uint8_t>& out) {
    out.clear();
    Writer w(out);
    const bool hasCold = !r.native.coldBytes.empty();
    const bool hasSda = r.sdaMask != 0;
    w.U32(r.entryPc);
    w.U32((r.gqrMask ? kFlagGqr : 0u) | (hasCold ? kFlagCold : 0u) | (hasSda ? kFlagSda : 0u) |
          (r.tier == Tier::Dragoon ? kFlagDragoon : 0u) | (r.hasLoop ? kFlagHasLoop : 0u));  // flags
    w.U64(r.requestHash);
    w.U64(r.contentHash);
    w.U32(r.options.maxInstructions);
    w.U32(r.options.maxBlocks);
    w.U32(r.options.followWindow);
    w.U32(static_cast<uint32_t>(r.code.size()));
    w.U32(static_cast<uint32_t>(r.words.size()));
    w.U32(static_cast<uint32_t>(r.native.bytes.size()));
    w.U32(static_cast<uint32_t>(r.native.relocs.size()));
    w.U32(r.gqrMask);  // reserved unless kFlagGqr
    if (r.gqrMask)
        for (uint32_t v : r.gqrAssumed) w.U32(v);
    if (hasCold) w.U32(static_cast<uint32_t>(r.native.coldBytes.size()));
    if (hasSda) {
        w.U32(r.sdaMask);
        w.U32(r.sdaAssumed[0]);
        w.U32(r.sdaAssumed[1]);
    }
    for (const ir::CodeRange& c : r.code) {
        w.U32(c.start);
        w.U32(c.end);
    }
    for (uint32_t word : r.words) w.U32(word);
    w.Bytes(r.native.bytes.data(), r.native.bytes.size());
    while (out.size() & 3) w.U8(0);
    if (hasCold) {
        w.Bytes(r.native.coldBytes.data(), r.native.coldBytes.size());
        while (out.size() & 3) w.U8(0);
    }
    for (const PortableReloc& p : r.native.relocs) {
        w.U32(p.offset);
        w.U8(static_cast<uint8_t>(p.kind));
        w.U8(static_cast<uint8_t>(p.cls));
        w.U8(p.inCold ? 1u : 0u);
        w.U8(0);
        w.U32(p.target);
        w.U32(static_cast<uint32_t>(p.next));
    }
}

bool PeekRecordKey(const uint8_t* data, size_t size, uint32_t* entryPc, uint64_t* requestHash) noexcept {
    if (size < kFixedBytes) return false;
    Reader rd(data, size);
    *entryPc = rd.U32();
    rd.U32();
    *requestHash = rd.U64();
    return true;
}

bool ParseRecord(const uint8_t* data, size_t size, RegionRecord& out) noexcept {
    if (!data || size < kFixedBytes) return false;
    Reader rd(data, size);
    out.entryPc = rd.U32();
    const uint32_t flags = rd.U32();
    if (flags & ~(kFlagGqr | kFlagCold | kFlagSda | kFlagDragoon | kFlagHasLoop)) return false;
    out.tier = (flags & kFlagDragoon) != 0 ? Tier::Dragoon : Tier::Baseline;
    out.hasLoop = (flags & kFlagHasLoop) != 0;
    out.unspecGqrMask = 0;
    out.unspecSdaMask = 0;
    out.requestHash = rd.U64();
    out.contentHash = rd.U64();
    out.options.maxInstructions = rd.U32();
    out.options.maxBlocks = rd.U32();
    out.options.followWindow = rd.U32();
    const uint32_t nRanges = rd.U32(), nWords = rd.U32(), codeSize = rd.U32(), nRelocs = rd.U32();
    const uint32_t gqrMask = rd.U32();
    if ((flags & kFlagGqr) ? (gqrMask == 0 || gqrMask > 0xFF) : gqrMask != 0) return false;
    out.gqrMask = static_cast<uint8_t>(gqrMask);
    for (uint32_t& v : out.gqrAssumed) v = 0;
    if (flags & kFlagGqr) {
        if (rd.left() < 32) return false;
        for (uint32_t& v : out.gqrAssumed) v = rd.U32();
    }
    uint32_t coldSize = 0;
    if (flags & kFlagCold) {
        if (rd.left() < 4) return false;
        coldSize = rd.U32();
        if (coldSize == 0 || coldSize > kMaxCode) return false;
    }
    out.sdaMask = 0;
    out.sdaAssumed[0] = 0;
    out.sdaAssumed[1] = 0;
    if (flags & kFlagSda) {
        if (rd.left() < 12) return false;
        const uint32_t sm = rd.U32();
        if (sm == 0 || sm > 3u) return false;
        out.sdaMask = static_cast<uint8_t>(sm);
        out.sdaAssumed[0] = rd.U32();
        out.sdaAssumed[1] = rd.U32();
    }
    if ((out.entryPc & 3) || nWords > kMaxWords || nRanges > nWords || nRanges == 0 || codeSize > kMaxCode ||
        codeSize == 0 || nRelocs > kMaxRelocs)
        return false;
    const uint64_t need = uint64_t{nRanges} * 8 + uint64_t{nWords} * 4 + ((uint64_t{codeSize} + 3) & ~uint64_t{3}) +
                          ((uint64_t{coldSize} + 3) & ~uint64_t{3}) + uint64_t{nRelocs} * kRelocBytes;
    if (need != rd.left()) return false;
    out.code.resize(nRanges);
    uint64_t words = 0;
    uint32_t prevEnd = 0;
    for (uint32_t i = 0; i < nRanges; ++i) {
        ir::CodeRange& c = out.code[i];
        c.start = rd.U32();
        c.end = rd.U32();
        if ((c.start & 3) || (c.end & 3) || c.end <= c.start || (i > 0 && c.start <= prevEnd)) return false;
        prevEnd = c.end;
        words += (c.end - c.start) / 4;
    }
    if (words != nWords) return false;
    out.words.resize(nWords);
    for (uint32_t i = 0; i < nWords; ++i) out.words[i] = rd.U32();
    const uint8_t* code = rd.Take(codeSize);
    out.native.bytes.assign(code, code + codeSize);
    rd.Take(((codeSize + 3) & ~3u) - codeSize);
    if (coldSize > 0) {
        const uint8_t* cold = rd.Take(coldSize);
        out.native.coldBytes.assign(cold, cold + coldSize);
        rd.Take(((coldSize + 3) & ~3u) - coldSize);
    } else {
        out.native.coldBytes.clear();
    }
    out.native.relocs.resize(nRelocs);
    const uint32_t symbols = HostSymbols::Get().size();
    for (uint32_t i = 0; i < nRelocs; ++i) {
        PortableReloc& p = out.native.relocs[i];
        p.offset = rd.U32();
        const uint8_t kind = rd.U8(), cls = rd.U8(), inCold = rd.U8(), pad = rd.U8();
        if (inCold > 1 || pad != 0) return false;
        p.inCold = inCold != 0;
        p.target = rd.U32();
        p.next = static_cast<int32_t>(rd.U32());
        if (kind < 1 || kind > 5 || cls < 1 || cls > 8) return false;
        if (p.inCold && coldSize == 0) return false;
        p.kind = static_cast<PKind>(kind);
        p.cls = static_cast<PClass>(cls);
        const uint32_t bufSize = p.inCold ? coldSize : codeSize;
        const uint32_t width = PKindWidth(p.kind);
        if (width == 0 || p.offset > bufSize || bufSize - p.offset < width) return false;
        if (p.cls == PClass::Symbol && p.target >= symbols) return false;
        if (p.cls == PClass::LinkSlot &&
            (p.target >= layout::kWindowSize || (p.target & 3u) != 0 || guest::Canonical(p.target) != p.target))
            return false;
        if (p.cls == PClass::ColdCode && (coldSize == 0 || p.target > coldSize)) return false;
        if (p.cls == PClass::HotCode && p.target > codeSize) return false;
        if ((p.kind == PKind::A64Adrp || p.kind == PKind::A64B26 || p.kind == PKind::A64Abs64) && (p.offset & 3u))
            return false;
        if (p.kind == PKind::X64Rel32 &&
            (p.next < static_cast<int64_t>(p.offset) + 4 || static_cast<int64_t>(p.next) > bufSize))
            return false;
    }
    return true;
}

void ReadWords(const Bus& bus, const std::vector<ir::CodeRange>& code, std::vector<uint32_t>& out) {
    out.clear();
    for (const ir::CodeRange& c : code)
        for (uint32_t a = c.start; a != c.end; a += 4) out.push_back(BusRead32(bus, a));
}

uint64_t GqrRequestHash(uint64_t requestHash, uint8_t mask, const uint32_t* values) noexcept {
    Hasher h(0x5059475152514851ull);  // "PYGQRQHQ"
    h.Add64(requestHash);
    h.Add32(mask);
    for (uint32_t n = 0; n < 8; ++n) h.Add32((mask >> n) & 1u ? values[n] : 0u);
    return h.Finish();
}

uint64_t DragoonRequestHash(uint64_t requestHash, uint8_t sdaMask, const uint32_t* sdaValues) noexcept {
    Hasher h(0x50594452474E5231ull);  // "PYDRGNR1"
    h.Add64(requestHash);
    h.Add32(sdaMask);
    for (uint32_t k = 0; k < 2; ++k) h.Add32((sdaMask >> k) & 1u ? sdaValues[k] : 0u);
    return h.Finish();
}

bool RecordMatches(const Bus& bus, const RegionRecord& r) noexcept {
    bool entry = false;
    size_t i = 0;
    for (const ir::CodeRange& c : r.code) {
        entry |= r.entryPc >= c.start && r.entryPc < c.end;
        for (uint32_t a = c.start; a != c.end; a += 4) {
            if (i >= r.words.size() || BusRead32(bus, a) != r.words[i]) return false;
            ++i;
        }
    }
    return entry && i == r.words.size();
}

}  // namespace poyo::rt
