// PoyoPC runtime: construction, the code cache (build / compile / publish), invalidation, hooks, flushes, and the Bus
// hooks guest stores reach. Execution (Run / Call, the IR loop, the C entry points) is in drive.cpp.
#include "runtime/runtime.h"

#include "base/base.h"
#include "base/hash.h"
#include "ir/passes.h"
#include "ir/passes_tier2.h"
#include "ir/regalloc.h"
#include "ir/verify.h"
#include "mem/guest_map.h"
#include "runtime/disk_cache.h"
#include "runtime/jit_abi.h"
#include "runtime/portable.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#if defined(__linux__)
#include <fcntl.h>
#include <unistd.h>
#endif

namespace poyopc {

std::unique_ptr<Engine> Engine::Create(const EngineOptions& options, std::string* error) noexcept {
    std::unique_ptr<rt::Runtime> runtime(new rt::Runtime(options));
    if (!runtime->Init(error)) return nullptr;
    return runtime;
}

namespace rt {
namespace {

std::unique_ptr<backend::Backend> CreateHostBackend() noexcept {
#if defined(POYO_RT_HAVE_BACKEND)
#if defined(POYO_HOST_X64)
    return backend::CreateX64Backend();
#else
    return backend::CreateA64Backend();
#endif
#else
    return nullptr;
#endif
}

// Halves a region's size limits after an allocation / compile failure. False when it cannot get smaller.
bool Shrink(frontend::RegionOptions& o) noexcept {
    if (o.maxInstructions <= 1) return false;
    o.maxInstructions = std::max<uint32_t>(1, o.maxInstructions / 2);
    o.maxBlocks = std::max<uint32_t>(2, o.maxBlocks / 2);
    return true;
}

uint64_t HashCodeRanges(const uint8_t* base, const std::vector<ir::CodeRange>& ranges,
                        uint64_t seed = 0) noexcept {
    Hasher h(seed);
    for (const ir::CodeRange& c : ranges) h.AddBytes(base + c.start, c.end - c.start);
    return h.Finish();
}

constexpr uint64_t kCodeHashSeed2 = 0x9E3779B97F4A7C15ull;

}  // namespace

Runtime::Runtime(const EngineOptions& options) noexcept : options_(options) {}

Runtime::~Runtime() {
    StopWorkers();
    disk_.reset();  // writes what is queued
}

bool Runtime::Init(std::string* error) noexcept {
    if (options_.gatherPipeAddress != 0 && !guest::IsMmio(options_.gatherPipeAddress)) {
        if (error) *error = "PoyoPC: EngineOptions::gatherPipeAddress is outside the MMIO window";
        return false;
    }
    pipe_ = options_.gatherPipeAddress;
    memory_ = GuestMemory::Create(error);
    if (!memory_) return false;
    bus_ = MakeBus(this, false);
    pageHead_.assign(kPages, kNil);
    noFoldPages_.assign(kPages, 0);
    if (!options_.jit) return true;
    std::unique_ptr<backend::Backend> backend = CreateHostBackend();
    if (!backend) return true;  // no backend for this host: IR-interpreter mode
    exec_ = ExecMemory::Create(options_.codeBytes, options_.dataBytes, error);
    if (!exec_) return false;
    backend::RuntimeSymbols symbols;
    symbols.lookup = &PoyoRtLookup;
    symbols.hook = &PoyoRtHook;
    symbols.hookFallback = &PoyoRtHookFallback;
    symbols.gqrWrite = &PoyoRtGqrWrite;
    symbols.promote = &PoyoRtPromote;
    symbols.gatherPipe = pipe_;
    symbols.skipUnchangedCodeStores = true;
    std::string why;
    if (!backend->EmitStubs(*exec_, symbols, stubs_, &why)) {
        if (error) *error = "PoyoPC: the backend could not emit its stubs: " + why;
        return false;
    }
    PerfMapEmitStubs(*exec_, stubs_);
    trampoline_ = reinterpret_cast<uint32_t (*)(State*, uint8_t*, uint32_t)>(
        reinterpret_cast<uintptr_t>(exec_->Executable(stubs_.trampoline)));
    PublishOffset(memory_->DispatchEntry(abi::kSentinelPc), stubs_.sentinelStub);
    backend_ = std::move(backend);
    if (!options_.diskCacheDir.empty()) OpenDiskCache();
    return true;
}

Bus Runtime::MakeBus(void* user, bool entry) const noexcept {
    Bus bus;
    bus.base = memory_->base();
    bus.slowStore = entry ? &SlowStoreEntry : &SlowStoreRuntime;
    bus.invalidate = entry ? &InvalidateEntry : &InvalidateRuntime;
    bus.timebase = entry ? &TimebaseEntry : &TimebaseRuntime;
    bus.user = user;
    return bus;
}

EngineCounters Runtime::counters() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return counters_;
}

// ---------------------------------------------------------------------------------------------------------------
// Code cache

uint32_t Runtime::NewRegionLocked() noexcept {
    uint32_t id;
    if (!freeIds_.empty()) {
        id = freeIds_.back();
        freeIds_.pop_back();
    } else {
        id = static_cast<uint32_t>(regions_.size());
        regions_.emplace_back();
    }
    regions_[id] = std::make_unique<Region>();
    regions_[id]->id = id;
    return id;
}

void Runtime::RegisterLocked(uint32_t id, const std::vector<ir::CodeRange>& code) noexcept {
    Region& r = *regions_[id];
    // Canonical RAM pieces of every decoded range, plus the entry word itself (so a region whose entry word did not
    // decode is still dropped when that word changes).
    const auto add = [&](uint32_t start, uint32_t end) {
        if (end <= start) return;
        guest::ForEachSpan(start, end - start, [&](uint32_t, uint32_t bytes, uint32_t canonical, bool ram) {
            if (ram) r.ranges.push_back({canonical, canonical + bytes});
        });
    };
    add(r.entryPc, r.entryPc + 4);
    for (const ir::CodeRange& c : code) add(c.start & ~3u, (c.end + 3) & ~3u);
    if (r.ranges.size() > 1) {
        std::sort(r.ranges.begin(), r.ranges.end(),
                  [](const ir::CodeRange& a, const ir::CodeRange& b) { return a.start < b.start; });
        size_t w = 0;
        for (size_t i = 0; i < r.ranges.size(); ++i) {
            if (w > 0 && r.ranges[i].start <= r.ranges[w - 1].end) {
                if (r.ranges[i].end > r.ranges[w - 1].end) r.ranges[w - 1].end = r.ranges[i].end;
            } else {
                r.ranges[w++] = r.ranges[i];
            }
        }
        r.ranges.resize(w);
    }
    r.codeHash = HashCodeRanges(memory_->base(), r.ranges);
    r.codeHash2 = HashCodeRanges(memory_->base(), r.ranges, kCodeHashSeed2);
    for (const ir::CodeRange& c : r.ranges) {
        memory_->MarkCode(c.start, c.end - c.start);
        memory_->SetPolicy(c.start, c.end - c.start, layout::kPolicyCode);
        for (uint32_t p = c.start >> kPageShift; p <= (c.end - 1) >> kPageShift; ++p) r.pages.push_back(p);
    }
    std::sort(r.pages.begin(), r.pages.end());
    r.pages.erase(std::unique(r.pages.begin(), r.pages.end()), r.pages.end());
    for (uint32_t p : r.pages) {
        uint32_t l;
        if (freeLink_ != kNil) {
            l = freeLink_;
            freeLink_ = links_[l].next;
        } else {
            l = static_cast<uint32_t>(links_.size());
            links_.push_back({});
        }
        links_[l] = {id, pageHead_[p]};
        pageHead_[p] = l;
    }
    if (r.original)
        originals_.Set(r.canon, id);
    else
        pcMap_.Set(r.canon, id);
    r.live = true;
}

Region* Runtime::BuildIrLocked(uint32_t pc, bool original) noexcept {
    auto f = std::make_unique<ir::Function>();
    std::string error;
    if (!frontend::BuildRegion(bus_, pc, CompileOptionsLocked(), *f, &error))
        Fatal("PoyoPC: no region at %08X: %s", pc, error.c_str());
#if !defined(NDEBUG)
    if (!ir::Verify(*f, &error)) Fatal("PoyoPC: the region at %08X does not verify: %s", pc, error.c_str());
#endif
    ir::RunDefaultPasses(*f);
    const uint32_t id = NewRegionLocked();
    Region& r = *regions_[id];
    r.entryPc = pc;
    r.canon = guest::Canonical(pc);
    r.fn = std::move(f);
    r.original = original;
    r.alive.store(1, std::memory_order_release);
    RegisterLocked(id, r.fn->code);
    ++counters_.irRegions;
    return &r;
}

Region* Runtime::CompileNativeLocked(uint32_t pc, bool* exhausted, bool original) noexcept {
    *exhausted = false;
    const bool directTier2 = !original && DirectTier2ActiveLocked();
    frontend::RegionOptions opt = CompileOptionsLocked();
    const ir::TargetRegs& target = backend_->Target();
    std::string error;
    uint64_t requestHash = 0;
    for (bool first = true;; first = false) {
        ir::Function f;
        if (!frontend::BuildRegion(bus_, pc, opt, f, &error))
            Fatal("PoyoPC: no region at %08X: %s", pc, error.c_str());
        if (first) requestHash = f.contentHash;
#if !defined(NDEBUG)
        if (!ir::Verify(f, &error)) Fatal("PoyoPC: the region at %08X does not verify: %s", pc, error.c_str());
#endif
        ir::RunDefaultPasses(f, /*fuse=*/false);
        uint8_t rawGqrMask = 0, rawSdaMask = 0;
        for (const ir::Block& blk : f.blocks) {
            for (ir::ValueId v : blk.insts) {
                const ir::Inst& in = f.insts[v];
                if (in.op != ir::Op::LoadReg) continue;
                const uint32_t gn = static_cast<uint32_t>(in.imm) - static_cast<uint32_t>(ir::Reg::Gqr0);
                if (gn < 8u) rawGqrMask |= static_cast<uint8_t>(1u << gn);
                else if (in.imm == static_cast<uint64_t>(ir::GprReg(2))) rawSdaMask |= 1u;
                else if (in.imm == static_cast<uint64_t>(ir::GprReg(13))) rawSdaMask |= 2u;
            }
        }
        if (directTier2) {
            bool specChanged = false;
            if (ir::SpecializeGqr(f, GqrAssumptionLocked()) > 0) {
                ir::LowerFloatPsqK(f);
                specChanged = true;
            }
            if (ir::SpecializeSda(f, SdaAssumptionLocked()) > 0) specChanged = true;
            auto readBusWord = [](void* u, uint32_t addr, uint32_t* out) noexcept -> bool {
                const auto* b = static_cast<const Bus*>(u);
                if (!guest::IsRam(addr)) return false;
                uint32_t raw = 0;
                std::memcpy(&raw, b->base + (addr & layout::kWindowMask), 4);
                *out = Bswap32(raw);
                return true;
            };
            if (ir::EliminateDeadCallStores(f, readBusWord, &bus_, opt.isHooked, opt.hookUser) > 0) specChanged = true;
            ir::RunTier2Passes(f, specChanged);
#if !defined(NDEBUG)
            if (!ir::Verify(f, &error))
                Fatal("PoyoPC: Tier 2 region at %08X does not verify: %s", pc, error.c_str());
#endif
        } else {
            if (ir::SpecializeGqr(f, GqrAssumptionLocked()) > 0 && ir::LowerFloatPsqK(f)) {
                ir::EliminateDeadCode(f);
                if (ir::ForwardGuestMemory(f)) ir::EliminateDeadCode(f);
                if (ir::CoalesceStores(f)) ir::EliminateDeadCode(f);
                if (ir::CoalesceLoads(f)) ir::EliminateDeadCode(f);
                if (ir::PairMemoryOps(f)) ir::EliminateDeadCode(f);
            }
            ir::FuseCompareBranches(f);
        }
        ir::Allocation alloc;
        if (!ir::Allocate(f, target, alloc, &error)) {
            if (!Shrink(opt)) break;
            ++counters_.shrinks;
            continue;
        }
        const uint32_t validity = exec_->AllocData(1, 1);
        if (validity == ExecMemory::kNoSpace) {
            *exhausted = true;
            return nullptr;
        }
        __atomic_store_n(exec_->Data(validity), uint8_t{1}, __ATOMIC_RELEASE);
        uint32_t promoteCounter = 0;
        bool hasLoop = false;
        if (options_.tier2 && options_.tier2Threshold > 0 && !original) {
            bool hasCall = false, hasSda = false;
            std::vector<uint32_t> rpoIdx(f.blocks.size(), ~0u);
            for (uint32_t i = 0; i < alloc.order.size(); ++i) rpoIdx[alloc.order[i]] = i;
            for (ir::BlockId b : alloc.order) {
                ir::BlockId succ[2];
                const uint32_t ns = ir::Successors(f, b, succ);
                for (uint32_t k = 0; k < ns; ++k)
                    if (rpoIdx[succ[k]] <= rpoIdx[b]) hasLoop = true;
                for (ir::ValueId v : f.blocks[b].insts) {
                    const ir::Inst& in = f.insts[v];
                    if (in.op == ir::Op::Call || in.op == ir::Op::CallIndirect) hasCall = true;
                    if (in.op == ir::Op::LoadReg &&
                        (in.imm == static_cast<uint64_t>(ir::GprReg(2)) ||
                         in.imm == static_cast<uint64_t>(ir::GprReg(13))))
                        hasSda = true;
                }
            }
            const bool trivialGetter = !hasLoop && !hasCall && !hasSda && f.blocks.size() == 1 && f.insts.size() < 24;
            if (!trivialGetter) {
                promoteCounter = exec_->AllocData(4, 4);
                if (promoteCounter == ExecMemory::kNoSpace) {
                    *exhausted = true;
                    return nullptr;
                }
                const uint32_t initThr =
                    hasLoop ? std::max<uint32_t>(16u, options_.tier2Threshold / 8u) : options_.tier2Threshold;
                __atomic_store_n(reinterpret_cast<uint32_t*>(exec_->Data(promoteCounter)), initThr, __ATOMIC_RELEASE);
            }
        }
        backend::RegionEnv env;
        env.exec = exec_.get();
        env.stubs = stubs_;
        env.validityData = validity;
        env.gatherPipe = pipe_;
        env.isOriginal = original;
        env.tier2 = directTier2;
        env.promoteCounter = promoteCounter;
        env.linkSlot = &LinkSlotCallback;
        env.linkSlotUser = this;
        backend::CompiledCode code;
        const bool emptyArena = exec_->codeUsed() <= stubs_.end && exec_->tier2Used() == 0 && exec_->coldUsed() == 0;
        if (!backend_->Compile(f, alloc, env, code, &error)) {
            // Out of arena, or a construct the backend cannot emit at this size. A full arena is told apart by the
            // room left: less than a generous estimate of this region's code. A region that does not fit an empty
            // arena is too big, not a reason to flush (that would loop): it shrinks like a refused one.
            const uint64_t hotRoom = env.tier2 && exec_->tier2Capacity() > 0
                                         ? (exec_->tier2Capacity() - exec_->tier2Used())
                                         : (exec_->hotCapacity() - exec_->codeUsed());
            const uint64_t coldRoom = exec_->coldCapacity() - exec_->coldUsed();
            const uint64_t dataRoom = exec_->dataCapacity() - exec_->dataUsed();
            const uint64_t need = std::max<uint64_t>(16u << 10, uint64_t{64} * f.insts.size());
            if (!emptyArena &&
                (hotRoom < need || (exec_->coldCapacity() > 0 && coldRoom < need) || dataRoom < 4096)) {
                *exhausted = true;
                return nullptr;
            }
            if (!Shrink(opt)) break;
            ++counters_.shrinks;
            continue;
        }
        const uint32_t id = NewRegionLocked();
        Region& r = *regions_[id];
        r.entryPc = pc;
        r.canon = guest::Canonical(pc);
        r.codeOffset = code.offset;
        r.validity = validity;
        r.original = original;
        r.tier2 = directTier2;
        r.unspecGqrMask = static_cast<uint8_t>(rawGqrMask & ~f.gqrMask);
        r.unspecSdaMask = static_cast<uint8_t>(rawSdaMask & ~f.sdaMask);
        GqrDependLocked(r, f.gqrMask);
        SdaDependLocked(r, f.sdaMask);
        RegisterLocked(id, f.code);
        ++counters_.nativeRegions;
        PerfMapAdd(exec_->Executable(code.offset), code.size,
                   original ? "poyo_orig" : (directTier2 ? "poyo_t2" : "poyo"), pc);
        if (code.coldSize > 0)
            PerfMapAdd(exec_->Executable(code.coldOffset), code.coldSize, "poyo_cold", pc);
        if (disk_ && !original) {  // a RunOriginal region's shape depends on its entry being hooked: not stored
            RegionRecord rec;
            frontend::RegionShape shape;
            shape.contentHash = f.contentHash;
            shape.code = f.code;
            size_t totalWords = 0;
            for (const ir::CodeRange& cr : shape.code)
                if (cr.end > cr.start) totalWords += (cr.end - cr.start) >> 2;
            shape.words.reserve(totalWords);
            bool rangesOk = !shape.code.empty();
            for (const ir::CodeRange& cr : shape.code) {
                if (cr.end <= cr.start) {
                    rangesOk = false;
                    break;
                }
                for (uint32_t a = cr.start; a != cr.end; a += 4) shape.words.push_back(BusRead32(bus_, a));
            }
            if (rangesOk && MakeRecord(f, opt, requestHash, code, *exec_, stubs_, validity, std::move(shape), rec,
                                       &LinkSlotCallback, this, promoteCounter, directTier2, hasLoop))
                Persist(rec);
            else
                ++counters_.unportable;
        }
        return &r;
    }
    // The backend refuses even a one-instruction region: run this pc in the IR interpreter for good.
    ++counters_.irFallbacks;
    Region* r = BuildIrLocked(pc, original);
    r->irForced = true;
    return r;
}

Region* Runtime::FindOrBuildLocked(uint32_t pc, bool allowNative) noexcept {
    const bool native = allowNative && backend_ && !arenaFull_;
    const uint32_t id = pcMap_.Find(guest::Canonical(pc));
    if (id != FlatMap::kNone) {
        Region* r = regions_[id].get();
        if (r->codeOffset != kNoCode || !native || r->irForced) return r;
        KillLocked(id);  // an IR stand-in built while the arena was full: compile it now
    }
    if (!native) {
        if (backend_) ++counters_.irFallbacks;
        return BuildIrLocked(pc);
    }
    bool exhausted = false;
    Region* r = ParkReviveOrStagedLocked(pc, &exhausted);
    if (!r && !exhausted && disk_) r = LoadFromDiskLocked(pc, &exhausted);
    if (!r && !exhausted) r = CompileNativeLocked(pc, &exhausted);
    if (exhausted) {
        arenaFull_ = true;
        reclaimPending_ = true;
        return nullptr;
    }
    return r;
}

Region* Runtime::FindOrBuildOriginalLocked(uint32_t pc, bool allowNative) noexcept {
    const bool native = allowNative && backend_ && !arenaFull_;
    const uint32_t id = originals_.Find(guest::Canonical(pc));
    if (id != FlatMap::kNone) {
        Region* r = regions_[id].get();
        if (r->codeOffset != kNoCode || !native || r->irForced) return r;
        KillLocked(id);  // an IR stand-in built while the arena was full: compile it now
    }
    if (!native) {
        if (backend_) ++counters_.irFallbacks;
        return BuildIrLocked(pc, true);
    }
    bool exhausted = false;
    Region* r = CompileNativeLocked(pc, &exhausted, true);  // never from the disk cache (frontend.h)
    if (exhausted) {
        arenaFull_ = true;
        reclaimPending_ = true;
        return nullptr;
    }
    return r;
}

uint32_t Runtime::GetOrAllocLinkSlotLocked(uint32_t canon) noexcept {
    const uint32_t existing = linkSlots_.Find(canon);
    if (existing != FlatMap::kNone) return existing;
    const uint32_t slot = exec_->AllocData(8, 8);
    if (slot == ExecMemory::kNoSpace) return ExecMemory::kNoSpace;
    const uint32_t curOff = ObserveOffset(memory_->DispatchEntry(canon));
    const uint64_t target = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(exec_->Executable(curOff)));
    __atomic_store_n(reinterpret_cast<uint64_t*>(exec_->Data(slot)), target, __ATOMIC_RELEASE);
    linkSlots_.Set(canon, slot);
    return slot;
}

uint32_t Runtime::LinkSlotCallback(void* user, uint32_t canon) noexcept {
    return static_cast<Runtime*>(user)->GetOrAllocLinkSlotLocked(canon);
}

void Runtime::PublishLocked(uint32_t canon, uint32_t offset) noexcept {
    guest::ForEachAlias(canon, [&](uint32_t a) {
        uint32_t* entry = memory_->DispatchEntry(a);
        if (ObserveOffset(entry) != offset) PublishOffset(entry, offset);
    });
    const uint32_t slot = linkSlots_.Find(canon);
    if (slot != FlatMap::kNone && exec_) {
        const uint64_t target = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(exec_->Executable(offset)));
        __atomic_store_n(reinterpret_cast<uint64_t*>(exec_->Data(slot)), target, __ATOMIC_RELEASE);
    }
}

void Runtime::UnpublishLocked(uint32_t canon, uint32_t offset) noexcept {
    guest::ForEachAlias(canon, [&](uint32_t a) {
        uint32_t* entry = memory_->DispatchEntry(a);
        if (ObserveOffset(entry) == offset) PublishOffset(entry, 0);
    });
    const uint32_t slot = linkSlots_.Find(canon);
    if (slot != FlatMap::kNone && exec_) {
        uint64_t expected = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(exec_->Executable(offset)));
        const uint64_t compileTarget = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(exec_->Executable(0)));
        __atomic_compare_exchange_n(reinterpret_cast<uint64_t*>(exec_->Data(slot)), &expected, compileTarget, false,
                                    __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    }
}

void Runtime::ParkLocked(Region& r) noexcept {
    if (r.original || r.codeOffset == kNoCode || r.ranges.empty()) return;
    constexpr size_t kMaxParkedPcs = 4096;
    constexpr size_t kMaxVersionsPerPc = 3;
    uint32_t idx = parkedMap_.Find(r.canon);
    if (idx == FlatMap::kNone) {
        if (parkedBuckets_.size() >= kMaxParkedPcs) ClearParkedLocked();
        idx = static_cast<uint32_t>(parkedBuckets_.size());
        parkedBuckets_.emplace_back();
        parkedMap_.Set(r.canon, idx);
    }
    auto& entries = parkedBuckets_[idx].entries;
    for (ParkedRegion& e : entries) {
        if (e.codeHash == r.codeHash && e.codeHash2 == r.codeHash2 && e.entryPc == r.entryPc) {
            if (r.tier2 || !e.tier2) {
                e.codeOffset = r.codeOffset;
                e.validity = r.validity;
                e.gqrMask = r.gqrMask;
                e.sdaMask = r.sdaMask;
                e.tier2 = r.tier2;
                e.ranges = std::move(r.ranges);
            }
            return;
        }
    }
    if (entries.size() >= kMaxVersionsPerPc) entries.erase(entries.begin());
    ParkedRegion p;
    p.entryPc = r.entryPc;
    p.canon = r.canon;
    p.codeOffset = r.codeOffset;
    p.validity = r.validity;
    p.gqrMask = r.gqrMask;
    p.sdaMask = r.sdaMask;
    p.tier2 = r.tier2;
    p.codeHash = r.codeHash;
    p.codeHash2 = r.codeHash2;
    p.ranges = std::move(r.ranges);
    entries.push_back(std::move(p));
}

Region* Runtime::ReviveLocked(uint32_t pc) noexcept {
    if (parkedBuckets_.empty()) return nullptr;
    const uint32_t canon = guest::Canonical(pc);
    const uint32_t idx = parkedMap_.Find(canon);
    if (idx == FlatMap::kNone) return nullptr;
    auto& entries = parkedBuckets_[idx].entries;
    const uint8_t* base = memory_->base();
    size_t best = entries.size();
    for (size_t i = 0; i < entries.size(); ++i) {
        const ParkedRegion& p = entries[i];
        if (p.entryPc != pc) continue;
        if (HashCodeRanges(base, p.ranges) != p.codeHash ||
            HashCodeRanges(base, p.ranges, kCodeHashSeed2) != p.codeHash2)
            continue;
        if (HookInRangesLocked(p.ranges)) continue;
        if (best == entries.size() || (p.tier2 && !entries[best].tier2)) best = i;
    }
    if (best == entries.size()) return nullptr;
    ParkedRegion p = std::move(entries[best]);
    entries.erase(entries.begin() + static_cast<std::ptrdiff_t>(best));
    __atomic_store_n(exec_->Data(p.validity), uint8_t{1}, __ATOMIC_RELEASE);
    const uint32_t id = NewRegionLocked();
    Region& r = *regions_[id];
    r.entryPc = p.entryPc;
    r.canon = p.canon;
    r.codeOffset = p.codeOffset;
    r.validity = p.validity;
    r.tier2 = p.tier2;
    GqrDependLocked(r, p.gqrMask);
    SdaDependLocked(r, p.sdaMask);
    RegisterLocked(id, p.ranges);
    return &r;
}

void Runtime::ClearStagedLocked() noexcept {
    stagedMap_.Clear();
    staged_.clear();
}

Region* Runtime::ParkReviveOrStagedLocked(uint32_t pc, bool* exhausted) noexcept {
    if (Region* r = ReviveLocked(pc)) return r;
    if (staged_.empty()) return nullptr;
    const uint32_t canon = guest::Canonical(pc);
    const uint32_t idx = stagedMap_.Find(canon);
    if (idx == FlatMap::kNone) return nullptr;
    stagedMap_.Erase(canon);
    std::unique_ptr<RegionRecord> rec = std::move(staged_[idx]);
    if (!rec || rec->entryPc != pc) return nullptr;
    // If this record was precompiled before r2/r13 or GQR0..7 initialized (Tier 1 or unspecialized reads),
    // discard it so CompileNativeLocked compiles a fresh specialized Tier 2 region in place.
    if (DirectTier2ActiveLocked()) {
        if (!rec->tier2) return nullptr;
        const uint8_t knownGqr = static_cast<uint8_t>(gqr_.known & ~gqr_.dynamic);
        if (rec->unspecGqrMask & knownGqr) return nullptr;
        const uint8_t knownSda = static_cast<uint8_t>(gqr_.sdaKnown & ~gqr_.sdaDynamic);
        const uint8_t nonZeroSda = static_cast<uint8_t>((gqr_.sdaValue[0] != 0 ? 1u : 0u) |
                                                        (gqr_.sdaValue[1] != 0 ? 2u : 0u));
        if (rec->unspecSdaMask & knownSda & nonZeroSda) return nullptr;
    }
    return InstallLocked(*rec, exhausted);
}

void Runtime::ClearParkedLocked() noexcept {
    parkedMap_.Clear();
    parkedBuckets_.clear();
}

void Runtime::DropParkedByGqrLocked(uint8_t bit) noexcept {
    for (auto& b : parkedBuckets_) {
        b.entries.erase(
            std::remove_if(b.entries.begin(), b.entries.end(),
                           [bit](const ParkedRegion& p) { return (p.gqrMask & bit) != 0; }),
            b.entries.end());
    }
}

void Runtime::DropParkedBySdaLocked(uint8_t bit) noexcept {
    for (auto& b : parkedBuckets_) {
        b.entries.erase(
            std::remove_if(b.entries.begin(), b.entries.end(),
                           [bit](const ParkedRegion& p) { return (p.sdaMask & bit) != 0; }),
            b.entries.end());
    }
}

void Runtime::KillLocked(uint32_t id, bool park) noexcept {
    Region& r = *regions_[id];
    if (!r.live) return;
    r.live = false;
    ++counters_.invalidated;
    if (r.codeOffset != kNoCode) {
        __atomic_store_n(exec_->Data(r.validity), uint8_t{0}, __ATOMIC_RELEASE);
        if (!r.original) UnpublishLocked(r.canon, r.codeOffset);
    } else {
        r.alive.store(0, std::memory_order_release);
    }
    if (r.original) {
        if (originals_.Find(r.canon) == id) originals_.Erase(r.canon);
    } else if (pcMap_.Find(r.canon) == id) {
        pcMap_.Erase(r.canon);
    }
    for (uint32_t p : r.pages) {
        uint32_t* at = &pageHead_[p];
        while (*at != kNil && links_[*at].region != id) at = &links_[*at].next;
        if (*at != kNil) {
            const uint32_t l = *at;
            *at = links_[l].next;
            links_[l].next = freeLink_;
            freeLink_ = l;
        }
        if (pageHead_[p] == kNil) {
            memory_->ClearPolicy(p << kPageShift, 1u << kPageShift, layout::kPolicyCode);
            memory_->ClearCode(p << kPageShift, 1u << kPageShift);
        }
    }
    if (r.codeOffset != kNoCode) {
        if (park) ParkLocked(r);
        // Nothing refers to a native region's metadata once it is unlinked (its code stays in the arena until the
        // next reclaim).
        regions_[id].reset();
        freeIds_.push_back(id);
    } else {
        retired_.push_back(id);  // IR frames may still hold it
    }
}

void Runtime::KillAllLocked() noexcept {
    for (uint32_t id = 0; id < regions_.size(); ++id)
        if (regions_[id] && regions_[id]->live) KillLocked(id);
}

bool Runtime::InvalidateLocked(uint32_t address, uint32_t size, uint32_t current, bool onlyIfChanged) noexcept {
    if (size == 0) return false;
    std::vector<uint32_t> victims;
    const uint8_t* policy = memory_->PolicyMap();
    const uint8_t* base = memory_->base();
    guest::ForEachSpan(address, size, [&](uint32_t, uint32_t bytes, uint32_t canonical, bool ram) {
        if (!ram) return;
        const uint32_t end = canonical + bytes;
        for (uint32_t p = canonical >> kPageShift; p <= (end - 1) >> kPageShift; ++p) {
            if (!(policy[p] & layout::kPolicyCode)) continue;
            const uint32_t lo = std::max(canonical, p << kPageShift);
            const uint32_t hi = std::min(end, (p + 1) << kPageShift);
            if (!memory_->TestCode(lo, hi - lo)) continue;
            for (uint32_t l = pageHead_[p]; l != kNil; l = links_[l].next) {
                const Region& r = *regions_[links_[l].region];
                for (const ir::CodeRange& c : r.ranges) {
                    if (c.start < hi && lo < c.end) {
                        if (!onlyIfChanged || HashCodeRanges(base, r.ranges) != r.codeHash) victims.push_back(r.id);
                        break;
                    }
                }
            }
        }
    });
    bool hit = false;
    for (uint32_t id : victims) {
        if (!regions_[id] || !regions_[id]->live) continue;
        hit |= current == kNil || id == current;
        KillLocked(id, /*park=*/true);
    }
    return hit;
}

void Runtime::FreeRetiredLocked() noexcept {
    // A dead IR region some IR loop frame still holds (any activation, also one suspended in a hook on another
    // fiber) stays until that frame lets go.
    size_t kept = 0;
    for (uint32_t id : retired_) {
        if (regions_[id]->irRefs.load(std::memory_order_acquire) != 0) {
            retired_[kept++] = id;
            continue;
        }
        regions_[id].reset();
        freeIds_.push_back(id);
    }
    retired_.resize(kept);
}

void Runtime::ReclaimLocked() noexcept {
    ClearParkedLocked();
    ClearStagedLocked();
    KillAllLocked();
    FreeRetiredLocked();
    pcMap_.Clear();
    originals_.Clear();
    linkSlots_.Clear();
    if (backend_) {
        hooks_.ForEach([&](uint32_t canon, uint32_t idx) {
            HookEntry& h = hookFns_[idx];
            if (h.leafStub != 0) {
                UnpublishLocked(canon, h.leafStub);
                h.leafStub = 0;
            }
        });
    }
    if (exec_) {
        exec_->Reset(stubs_.end);
        exec_->ResetData(stubs_.dataEnd);  // keeps the backend's constants
    }
    arenaFull_ = false;
    reclaimPending_ = false;
    ++counters_.reclaims;
    reclaimGen_.fetch_add(1, std::memory_order_release);
    if (backend_) {
        hooks_.ForEach([&](uint32_t canon, uint32_t idx) { (void)PublishHookLocked(canon, hookFns_[idx]); });
    }
}

uint32_t Runtime::PublishHookLocked(uint32_t canon, HookEntry& h) noexcept {
    if (!backend_) return 0;
    if (h.leaf && h.leafStub == 0 && exec_ && !arenaFull_) {
        const uint32_t pipeDelta = pipe_ ? static_cast<uint32_t>(kGatherPipeBufferBytes - 8) : 0u;
        h.leafStub = backend_->EmitLeafHookStub(*exec_, stubs_, reinterpret_cast<const void*>(h.fn), h.user, pipeDelta);
        if (h.leafStub != 0 && exec_->codeUsed() > h.leafStub)
            PerfMapAdd(exec_->Executable(h.leafStub), static_cast<size_t>(exec_->codeUsed() - h.leafStub), "poyo_leaf",
                       canon | 0x80000000u);
    }
    const uint32_t target = h.leafStub != 0 ? h.leafStub : stubs_.hookStub;
    PublishLocked(canon, target);
    return target;
}

// ---------------------------------------------------------------------------------------------------------------
// Engine API

void Runtime::InvalidateRange(uint32_t address, uint32_t size) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    InvalidateLocked(address, size, kNil);
}

void Runtime::InvalidateIfChanged(uint32_t address, uint32_t size) noexcept {
    if (size == 0 || !memory_->AnyPolicy(address, size, layout::kPolicyCode)) return;
    std::lock_guard<std::mutex> lock(mutex_);
    InvalidateLocked(address, size, kNil, /*onlyIfChanged=*/true);
}

void Runtime::Write(uint32_t address, const void* data, uint32_t size) noexcept {
    if (size == 0) return;
    std::lock_guard<std::mutex> lock(mutex_);
    if (memory_->AnyPolicy(address, size, layout::kPolicyCode)) {
        const uint8_t* in = static_cast<const uint8_t*>(data);
        const uint8_t* base = memory_->base();
        guest::ForEachSpan(address, size, [&](uint32_t, uint32_t n, uint32_t canonical, bool ram) {
            if (ram && std::memcmp(base + canonical, in, n) != 0) {
                for (uint32_t p = canonical >> kPageShift; p <= (canonical + n - 1) >> kPageShift; ++p)
                    noFoldPages_[p] = 1;
                InvalidateLocked(canonical, n, kNil);
            }
            in += n;
        });
    }
    memory_->Write(address, data, size);
}

void Runtime::WriteDeferred(uint32_t address, const void* data, uint32_t size) noexcept {
    if (size == 0) return;
    std::lock_guard<std::mutex> lock(mutex_);
    if (memory_->AnyPolicy(address, size, layout::kPolicyCode)) {
        const uint8_t* in = static_cast<const uint8_t*>(data);
        const uint8_t* base = memory_->base();
        guest::ForEachSpan(address, size, [&](uint32_t, uint32_t n, uint32_t canonical, bool ram) {
            if (ram && std::memcmp(base + canonical, in, n) != 0) {
                for (uint32_t p = canonical >> kPageShift; p <= (canonical + n - 1) >> kPageShift; ++p)
                    noFoldPages_[p] = 1;
            }
            in += n;
        });
    }
    memory_->Write(address, data, size);
}

void Runtime::InvalidateGranules(const uint32_t* offsets, size_t count, uint32_t granule) noexcept {
    if (count == 0 || granule == 0) return;
    std::lock_guard<std::mutex> lock(mutex_);
    for (size_t i = 0; i < count; ++i) {
        const uint32_t o = offsets[i] & layout::kWindowMask;
        if (memory_->AnyPolicy(o, granule, layout::kPolicyCode)) InvalidateLocked(o, granule, kNil);
    }
}

Runtime::HookEntry* Runtime::FindHookLocked(uint32_t canon) noexcept {
    if (hooks_.size() == 0) return nullptr;
    const uint32_t i = hooks_.Find(canon);
    return i == FlatMap::kNone ? nullptr : &hookFns_[i];
}

void Runtime::PublishHooksLocked() noexcept {
    if (hooks_.size() == 0) {
        hookSnap_.store(nullptr, std::memory_order_release);
        return;
    }
    uint32_t cap = 16;
    while (cap < hooks_.size() * 2u) cap <<= 1;
    auto snap = std::make_unique<HookSnapshot>();
    snap->mask = cap - 1u;
    snap->slots.resize(cap);
    hooks_.ForEach([&](uint32_t canon, uint32_t idx) {
        uint32_t pos = ((canon >> 2) * 0x9E3779B1u) & snap->mask;
        while (snap->slots[pos].canon != HookSnapshot::kEmpty) pos = (pos + 1u) & snap->mask;
        snap->slots[pos] = {canon, hookFns_[idx]};
    });
    const HookSnapshot* raw = snap.get();
    hookSnaps_.push_back(std::move(snap));
    hookSnap_.store(raw, std::memory_order_release);
}

frontend::RegionOptions Runtime::CompileOptionsLocked() const noexcept {
    frontend::RegionOptions opt;
    opt.isHooked = [](void* user, uint32_t pc) {
        return static_cast<Runtime*>(user)->FindHookLocked(guest::Canonical(pc) & ~3u) != nullptr;
    };
    opt.hookUser = const_cast<Runtime*>(this);
    return opt;
}

bool Runtime::HookInRangesLocked(const std::vector<ir::CodeRange>& code) const noexcept {
    // A binary search per canonical piece of each range in the sorted hook list (installs of big records stay cheap).
    if (hookPcs_.empty()) return false;
    bool hit = false;
    for (const ir::CodeRange& c : code) {
        if (c.end <= c.start) continue;
        guest::ForEachSpan(c.start, c.end - c.start, [&](uint32_t, uint32_t bytes, uint32_t canonical, bool) {
            const auto it = std::lower_bound(hookPcs_.begin(), hookPcs_.end(), canonical & ~3u);
            hit = hit || (it != hookPcs_.end() && *it < canonical + bytes);
        });
        if (hit) return true;
    }
    return false;
}

void Runtime::SetHook(uint32_t pc, HookFn fn, void* user) noexcept { SetHookImpl(pc, fn, user, false); }

void Runtime::SetLeafHook(uint32_t pc, HookFn fn, void* user) noexcept { SetHookImpl(pc, fn, user, true); }

void Runtime::SetHookImpl(uint32_t pc, HookFn fn, void* user, bool leaf) noexcept {
    if (!fn) return ClearHook(pc);
    std::lock_guard<std::mutex> lock(mutex_);
    const uint32_t canon = guest::Canonical(pc) & ~3u;
    uint32_t oldStub = 0;
    uint32_t i = hooks_.Find(canon);
    if (i == FlatMap::kNone) {
        // A new hook: regions that decoded the word may have inlined a call to it or run through it (frontend.h);
        // drop them, so the hook fires from now on. (Updating a registered hook's function needs nothing.)
        InvalidateLocked(canon, 4, kNil);
        ClearParkedLocked();
        // Reuse a cleared slot (embedders may set and clear hooks every frame).
        for (i = 0; i < hookFns_.size() && hookFns_[i].fn; ++i) {
        }
        if (i == hookFns_.size()) hookFns_.push_back({});
        hookFns_[i] = {fn, user, leaf, 0};
        hooks_.Set(canon, i);
        hookPcs_.insert(std::lower_bound(hookPcs_.begin(), hookPcs_.end(), canon), canon);
    } else {
        oldStub = hookFns_[i].leafStub ? hookFns_[i].leafStub : stubs_.hookStub;
        hookFns_[i] = {fn, user, leaf, 0};
    }
    PublishHooksLocked();
    if (backend_) {
        if (oldStub != 0) UnpublishLocked(canon, oldStub);
        (void)PublishHookLocked(canon, hookFns_[i]);
    }
}

void Runtime::ClearHook(uint32_t pc) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    const uint32_t canon = guest::Canonical(pc) & ~3u;
    const uint32_t i = hooks_.Find(canon);
    if (i == FlatMap::kNone) return;
    const uint32_t oldStub = hookFns_[i].leafStub ? hookFns_[i].leafStub : stubs_.hookStub;
    hooks_.Erase(canon);
    hookPcs_.erase(std::lower_bound(hookPcs_.begin(), hookPcs_.end(), canon));
    hookFns_[i] = {nullptr, nullptr, false, 0};
    PublishHooksLocked();
    if (backend_) UnpublishLocked(canon, oldStub);
    // The RunOriginal region decoded the word (its entry). Regions that end at the pc without decoding it stay: their
    // exit there now reaches the guest code through dispatch.
    InvalidateLocked(canon, 4, kNil);
}

void Runtime::SetStoreHandler(StoreHandler fn, void* user) noexcept {
    std::lock_guard<std::mutex> lock(callbackMu_);
    const uint32_t seq = storeSeq_.load(std::memory_order_relaxed);
    storeSeq_.store(seq + 1u, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    storeFn_.store(fn, std::memory_order_relaxed);
    storeUser_.store(user, std::memory_order_relaxed);
    storeSeq_.store(seq + 2u, std::memory_order_release);
}

void Runtime::MmioStore(uint32_t address, const uint8_t* bytes, uint32_t size) const noexcept {
    StoreHandler fn = nullptr;
    void* user = nullptr;
    for (;;) {
        const uint32_t seq1 = storeSeq_.load(std::memory_order_acquire);
        if (seq1 & 1u) continue;
        fn = storeFn_.load(std::memory_order_relaxed);
        user = storeUser_.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (storeSeq_.load(std::memory_order_relaxed) == seq1) break;
    }
    if (fn) fn(user, address, bytes, size);
}

void Runtime::SetTimebase(uint64_t (*timebase)(void* user), void* user) noexcept {
    std::lock_guard<std::mutex> lock(callbackMu_);
    const uint32_t seq = timebaseSeq_.load(std::memory_order_relaxed);
    timebaseSeq_.store(seq + 1u, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    timebaseFn_.store(timebase, std::memory_order_relaxed);
    timebaseUser_.store(user, std::memory_order_relaxed);
    timebaseSeq_.store(seq + 2u, std::memory_order_release);
}

uint64_t Runtime::ReadTimebase() const noexcept {
    uint64_t (*fn)(void*) = nullptr;
    void* user = nullptr;
    for (;;) {
        const uint32_t seq1 = timebaseSeq_.load(std::memory_order_acquire);
        if (seq1 & 1u) continue;
        fn = timebaseFn_.load(std::memory_order_relaxed);
        user = timebaseUser_.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (timebaseSeq_.load(std::memory_order_relaxed) == seq1) break;
    }
    return fn ? fn(user) : 0;
}

void Runtime::RequestStop() noexcept {
    stopEpoch_.fetch_add(1, std::memory_order_acq_rel);
    if (!backend_) return;
    // Compiled code only reaches PoyoRtLookup (where the stop is seen) through a dispatch entry of 0, so every
    // published entry goes back to 0; lookups republish them.
    std::lock_guard<std::mutex> lock(mutex_);
    for (const std::unique_ptr<Region>& r : regions_)
        if (r && r->live && r->codeOffset != kNoCode) UnpublishLocked(r->canon, r->codeOffset);
    hooks_.ForEach([&](uint32_t canon, uint32_t idx) {
        const uint32_t stub = hookFns_[idx].leafStub ? hookFns_[idx].leafStub : stubs_.hookStub;
        UnpublishLocked(canon, stub);
    });
}

void Runtime::Flush() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    KillAllLocked();
    if (active_.load(std::memory_order_seq_cst) == 0) {
        ReclaimLocked();
    } else {
        reclaimPending_ = true;  // compiled frames may exist: the memory is reused at the next safe point
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Bus hooks

bool Runtime::SlowStore(Entry* e, uint32_t address, const uint8_t* bytes, uint32_t size) noexcept {
    if (size == 0) return false;
    const uint32_t last = address + size - 1;
    // The MMIO window is not adjacent to RAM, so a store touches one or the other. No lock: never code.
    if (guest::IsMmio(address) || guest::IsMmio(last)) {
        if (e && pipe_) {
            if (backend::IsGatherPipeStore(pipe_, address)) {
                PipeAppend(*e, bytes, size);
                return false;
            }
            PipeDrain(*e);  // the pipe's earlier bytes reach the handler before this store
        }
        MmioStore(address, bytes, size);
        return false;
    }
    if (!guest::IsRam(address) && !guest::IsRam(last)) return false;  // unbacked space: dropped, no lock needed
    std::lock_guard<std::mutex> lock(mutex_);
    bool hit = false;
    if (memory_->AnyPolicy(address, size, layout::kPolicyCode)) {
        // Guest stores to code pages (notably Gecko codehandlers rewriting identical patches every frame): if every
        // byte landing in RAM is already identical, no instruction changed and no region needs invalidation.
        bool changed = false;
        const uint8_t* in = bytes;
        const uint8_t* base = memory_->base();
        guest::ForEachSpan(address, size, [&](uint32_t, uint32_t n, uint32_t canonical, bool ram) {
            if (ram && std::memcmp(base + canonical, in, n) != 0) {
                changed = true;
                for (uint32_t p = canonical >> kPageShift; p <= (canonical + n - 1) >> kPageShift; ++p)
                    noFoldPages_[p] = 1;
            }
            in += n;
        });
        if (!changed) return false;
        if (memory_->TestCode(address, size)) hit = InvalidateLocked(address, size, e ? e->current : kNil);
    }
    memory_->Write(address, bytes, size);
    return hit;
}

void Runtime::PipeBegin(Entry& e) const noexcept {
    State& s = *e.state;
    if (pipe_) {
        s.scratch[abi::kSlotPipeCursor] = reinterpret_cast<uint64_t>(e.pipe);
        s.scratch[abi::kSlotPipeLimit] = reinterpret_cast<uint64_t>(e.pipe + kGatherPipeBufferBytes - 8);
    } else {
        s.scratch[abi::kSlotPipeCursor] = 1;  // > limit: compiled code never appends
        s.scratch[abi::kSlotPipeLimit] = 0;
    }
}

void Runtime::PipeAppend(Entry& e, const uint8_t* bytes, uint32_t size) noexcept {
    if (size == 0) return;
    if (size > kGatherPipeBufferBytes) {
        PipeDrain(e);
        MmioStore(pipe_, bytes, size);
        return;
    }
    uint64_t& cursor = e.state->scratch[abi::kSlotPipeCursor];
    uint8_t* at = reinterpret_cast<uint8_t*>(cursor);
    if (static_cast<size_t>(e.pipe + kGatherPipeBufferBytes - at) < size) {
        PipeDrain(e);
        at = e.pipe;
    }
    std::memcpy(at, bytes, size);
    cursor = reinterpret_cast<uint64_t>(at + size);
}

void Runtime::PipeDrain(Entry& e) noexcept {
    if (!pipe_) return;
    uint64_t& cursor = e.state->scratch[abi::kSlotPipeCursor];
    const uint32_t n = static_cast<uint32_t>(reinterpret_cast<uint8_t*>(cursor) - e.pipe);
    if (n == 0) return;
    cursor = reinterpret_cast<uint64_t>(e.pipe);
    MmioStore(pipe_, e.pipe, n);
}

void Runtime::SlowStoreEntry(void* user, uint32_t address, const uint8_t* bytes, uint32_t size) noexcept {
    Entry* e = static_cast<Entry*>(user);
    if (e->rt->SlowStore(e, address, bytes, size)) e->state->scratch[abi::kSlotFlags] |= 1;
}

void Runtime::SlowStoreRuntime(void* user, uint32_t address, const uint8_t* bytes, uint32_t size) noexcept {
    static_cast<Runtime*>(user)->SlowStore(nullptr, address, bytes, size);
}

void Runtime::InvalidateEntry(void* user, uint32_t address, uint32_t size) noexcept {
    Runtime* rt = static_cast<Entry*>(user)->rt;
    if (size == 0 || !rt->memory_->AnyPolicy(address, size, layout::kPolicyCode)) return;
    std::lock_guard<std::mutex> lock(rt->mutex_);
    rt->InvalidateLocked(address, size, kNil, /*onlyIfChanged=*/true);
}

void Runtime::InvalidateRuntime(void* user, uint32_t address, uint32_t size) noexcept {
    Runtime* rt = static_cast<Runtime*>(user);
    if (size == 0 || !rt->memory_->AnyPolicy(address, size, layout::kPolicyCode)) return;
    std::lock_guard<std::mutex> lock(rt->mutex_);
    rt->InvalidateLocked(address, size, kNil, /*onlyIfChanged=*/true);
}

uint64_t Runtime::TimebaseEntry(void* user) noexcept {
    Entry* e = static_cast<Entry*>(user);
    e->rt->PipeDrain(*e);  // a call into the embedder (engine.h ordering rule)
    return e->rt->ReadTimebase();
}
uint64_t Runtime::TimebaseRuntime(void* user) noexcept { return static_cast<Runtime*>(user)->ReadTimebase(); }

void PerfMapAdd(const void* code, size_t size, const char* prefix, uint32_t pc) noexcept {
#if defined(__linux__)
    static const bool enabled = [] {
        const char* v = std::getenv("POYOPC_PERF_MAP");
        return v != nullptr && v[0] != '\0' && v[0] != '0';
    }();
    if (!enabled || !code || size == 0) return;
    static std::mutex mu;
    static FILE* file = [] {
        char path[64];
        std::snprintf(path, sizeof(path), "/tmp/perf-%d.map", static_cast<int>(getpid()));
        const int fd = ::open(path, O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0) return static_cast<FILE*>(nullptr);
        FILE* f = ::fdopen(fd, "a");
        if (f != nullptr)
            std::setvbuf(f, nullptr, _IOLBF, 0);
        else
            ::close(fd);
        return f;
    }();
    if (!file) return;
    std::lock_guard<std::mutex> lock(mu);
    const unsigned long long addr = static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(code));
    if (pc != 0)
        std::fprintf(file, "%llx %zx %s_%08X\n", addr, size, prefix, pc);
    else
        std::fprintf(file, "%llx %zx %s\n", addr, size, prefix);
#else
    (void)code;
    (void)size;
    (void)prefix;
    (void)pc;
#endif
}

void PerfMapEmitStubs(const ExecMemory& exec, const backend::StubOffsets& stubs) noexcept {
#if defined(__linux__)
    struct Entry {
        uint32_t offset;
        const char* name;
    };
    static constexpr const char* kHelperNames[16] = {
        "poyo_stub_store1",  "poyo_stub_store2",  "poyo_stub_store4",  "poyo_stub_store8",
        "poyo_stub_snan",    "poyo_stub_d2s",     "poyo_stub_reset",   "poyo_stub_dispatch",
        "poyo_stub_iexit",   "poyo_stub_gqr",     "poyo_stub_psqld0",  "poyo_stub_psqld1",
        "poyo_stub_psqst0",  "poyo_stub_psqst1",  "poyo_stub_fexit",   "poyo_stub_promote",
    };
    std::array<Entry, 23> list{};
    size_t n = 0;
    auto push = [&](uint32_t off, const char* name) {
        if (off < stubs.end) list[n++] = {off, name};
    };
    push(stubs.compileStub, "poyo_stub_compile");
    push(stubs.exitStub, "poyo_stub_exit");
    push(stubs.sentinelStub, "poyo_stub_sentinel");
    push(stubs.hookStub, "poyo_stub_hook");
    if (stubs.leafHookFallback != 0) push(stubs.leafHookFallback, "poyo_stub_leaf_fallback");
    push(stubs.staleReturnStub, "poyo_stub_stale_return");
    push(stubs.trampoline, "poyo_stub_trampoline");
    for (size_t i = 0; i < 16; ++i)
        if (stubs.helpers[i] != 0) push(stubs.helpers[i], kHelperNames[i]);
    std::sort(list.begin(), list.begin() + static_cast<std::ptrdiff_t>(n),
              [](const Entry& a, const Entry& b) { return a.offset < b.offset; });
    for (size_t i = 0; i < n; ++i) {
        const uint32_t next = (i + 1 < n) ? list[i + 1].offset : stubs.end;
        if (next > list[i].offset)
            PerfMapAdd(exec.Executable(list[i].offset), static_cast<size_t>(next - list[i].offset), list[i].name);
    }
#else
    (void)exec;
    (void)stubs;
#endif
}

}  // namespace rt
}  // namespace poyopc
