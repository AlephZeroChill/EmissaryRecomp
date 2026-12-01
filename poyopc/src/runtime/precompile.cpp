// PoyoPC runtime: ahead-of-time compilation and the disk cache's use by the engine.
//
// Threads. Precompile queues pcs for worker threads (EngineOptions::compileThreads). A worker compiles into its own
// scratch ExecMemory (same stubs, so the same stub offsets and constants), without the engine lock; the result is
// made portable (portable.h) and installed under the lock into the engine's arena exactly like a disk-cache record:
// compare the guest words with memory, allocate, copy, relocate, publish, register. The engine's own on-demand
// compiles stay under the lock (unchanged); each of them is persisted too.
//
// Words. A record carries the guest words its code was compiled from (DiscoverRegion's), and is dropped unless that
// discovery gives the same content hash and ranges as the build. Workers never read guest memory without the engine
// lock (slow-path guest stores write it under the lock): under the lock they discover the region and copy its span of
// guest bytes into a private snapshot, then build from the snapshot's bus. Disk records are read from the file
// outside the lock and compared with memory under it. Install compares the stored words with memory under the lock.
// Loads do not rediscover: equal words at the stored pcs make discovery (a function of entry pc, options and the words
// it decodes) reproduce the same region, so a word comparison is the whole proof.
#include "runtime/runtime.h"

#include "base/base.h"
#include "base/cpu_features.h"
#include "base/hash.h"
#include "ir/passes.h"
#include "ir/passes_tier2.h"
#include "ir/regalloc.h"
#include "ir/verify.h"
#include "mem/guest_map.h"
#include "mem/layout.h"
#include "runtime/disk_cache.h"
#include "runtime/introspect.h"
#include "runtime/jit_abi.h"
#include "runtime/portable.h"

#include <algorithm>
#include <iterator>
#include <cinttypes>
#include <cstddef>
#include <cstdio>

namespace poyopc::rt {
namespace {

constexpr uint32_t kCacheFormat = 4;
// Each worker compiles one region at a time into a small reusable scratch arena and passes the engine arena's full
// capacity through RegionEnv::targetArenaCapacity (so AArch64 picks identical branch forms without allocating 256 MiB
// per worker). The scratch arena is reset before every compile, so only the stubs plus one region's pages are touched.
constexpr uint64_t kScratchCode = 4ull << 20;
constexpr uint64_t kScratchData = 256ull << 10;

bool Shrink(frontend::RegionOptions& o) noexcept {
    if (o.maxInstructions <= 1) return false;
    o.maxInstructions = std::max<uint32_t>(1, o.maxInstructions / 2);
    o.maxBlocks = std::max<uint32_t>(2, o.maxBlocks / 2);
    return true;
}

bool SameStubs(const backend::StubOffsets& a, const backend::StubOffsets& b) noexcept {
    return a.compileStub == b.compileStub && a.exitStub == b.exitStub && a.sentinelStub == b.sentinelStub &&
           a.hookStub == b.hookStub && a.hookMismatch == b.hookMismatch && a.hookGo == b.hookGo &&
           a.leafHookFallback == b.leafHookFallback && a.staleReturnStub == b.staleReturnStub &&
           a.trampoline == b.trampoline && a.end == b.end && a.constData == b.constData && a.dataEnd == b.dataEnd &&
           a.gqrTable == b.gqrTable && a.sdaTable == b.sdaTable &&
           std::equal(std::begin(a.helpers), std::end(a.helpers), std::begin(b.helpers));
}

// A worker's view of the hook set: the canonical hooked pcs copied under the engine lock with its snapshot, so its
// discovery (under the lock) and its build (outside it) see the same boundaries (frontend.h "Hook boundaries").
// InstallLocked checks the record against the hooks of the moment again.
bool InSortedHooks(void* user, uint32_t pc) {
    const auto& hooks = *static_cast<const std::vector<uint32_t>*>(user);
    return std::binary_search(hooks.begin(), hooks.end(), guest::Canonical(pc) & ~3u);
}
frontend::RegionOptions WithHooks(frontend::RegionOptions o, const std::vector<uint32_t>& hooks) noexcept {
    if (!hooks.empty()) {
        o.isHooked = &InSortedHooks;
        o.hookUser = const_cast<std::vector<uint32_t>*>(&hooks);
    }
    return o;
}

bool SameRanges(const std::vector<ir::CodeRange>& a, const std::vector<ir::CodeRange>& b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (a[i].start != b[i].start || a[i].end != b[i].end) return false;
    return true;
}

const char* HostTag() noexcept {
#if defined(POYO_HOST_X64)
#if defined(_WIN32)
    return "x64-win";
#elif defined(__APPLE__)
    return "x64-macos";
#else
    return "x64-linux";
#endif
#else
#if defined(_WIN32)
    return "a64-win";
#elif defined(__APPLE__)
    return "a64-macos";
#else
    return "a64-linux";
#endif
#endif
}

// Everything compiled code depends on besides the guest words it was compiled from.
uint64_t CacheFingerprint(const backend::StubOffsets& stubs, const ExecMemory& exec, const io::ModuleIdentity& module,
                          uint32_t gatherPipe, bool tier2) noexcept {
    Hasher h(0x504F594F43414348ull);  // "POYOCACH"
    h.Add32(kCacheFormat);
    for (const char* t = HostTag(); *t; ++t) h.Add32(static_cast<uint8_t>(*t));
    h.Add32(frontend::kFrontendVersion);
    // Engine build: the module holding the backends (any rebuild retires the directory).
    h.Add64(module.size);
    h.Add64(module.mtime);
    // ABI: State layout, scratch slots, pinned-register biases, guest memory layout, sentinel.
    h.Add32(sizeof(State));
    h.Add32(offsetof(State, cr));
    h.Add32(offsetof(State, lr));
    h.Add32(offsetof(State, fpr));
    h.Add32(offsetof(State, scratch));
    h.Add32(offsetof(State, spr));
    h.Add32(abi::kScratchSlots);
    h.Add32(abi::kSlotSpill);
    h.Add32(static_cast<uint32_t>(abi::kCtxBiasX64));
    h.Add32(static_cast<uint32_t>(abi::kCtxBiasA64));
    h.Add32(abi::kSentinelPc);
    h.Add64(static_cast<uint64_t>(layout::kDispatchOffset));
    h.Add64(static_cast<uint64_t>(layout::kPolicyOffset));
    h.Add64(static_cast<uint64_t>(layout::kDirtyOffset));
    h.Add64(static_cast<uint64_t>(layout::kCodeMapOffset));
    h.Add32(layout::kWindowMask);
    h.Add32(static_cast<uint32_t>(ir::Op::Count));
    h.Add64(HostSymbols::Get().fingerprint());
    // The stubs' placement and the backend's constants (Stub / Const relocations are relative to them).
    for (uint32_t v : {stubs.compileStub, stubs.exitStub, stubs.sentinelStub, stubs.hookStub, stubs.leafHookFallback,
                       stubs.staleReturnStub, stubs.trampoline,
                       stubs.end, stubs.constData, stubs.dataEnd, stubs.gqrTable, stubs.sdaTable})
        h.Add32(v);
    for (uint32_t v : stubs.helpers) h.Add32(v);
    // The arena's capacity (code forms may depend on it; records are only placed into arenas of the same size).
    h.Add64(exec.codeCapacity());
    h.AddBytes(exec.Data(stubs.constData), stubs.dataEnd - stubs.constData);
    // CPU features the x86-64 backend may use (CreateX64Backend: HostCpuFeatures, masked by what CPUID reports).
    const CpuFeatures& host = HostCpuFeatures();
    const CpuFeatures detected = DetectCpuFeatures();
    uint32_t mask = 0;
    for (int i = 0; i < static_cast<int>(CpuFeature::Count); ++i) {
        const auto f = static_cast<CpuFeature>(i);
        if (HasFeature(host, f) && HasFeature(detected, f)) mask |= 1u << i;
    }
    h.Add32(mask);
    // The write-gather pipe: stores to its constant address compile to inline appends (backend.h RegionEnv).
    h.Add32(gatherPipe & layout::kWindowMask);
    // Whether Tier 1 regions include a promotion countdown relocation.
    h.Add32(tier2 ? 1u : 0u);
    return h.Finish();
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------------
// Disk cache

void Runtime::OpenDiskCache() noexcept {
    const io::ModuleIdentity module = io::CurrentModuleIdentity();
    if (!module.ok) return;  // no way to tell engine builds apart: no cache
    const uint32_t t2Mode = (options_.tier2 ? 1u : 0u) | (options_.tier2 && options_.tier2Threshold > 0 ? 2u : 0u);
    const uint64_t fp = CacheFingerprint(stubs_, *exec_, module, pipe_, t2Mode != 0) ^ (uint64_t{t2Mode} << 56);
    char dir[64];
    std::snprintf(dir, sizeof dir, "%s-%016" PRIx64, HostTag(), fp);
    disk_ = DiskCache::Open(options_.diskCacheDir, dir, fp, nullptr);
}

void Runtime::ReadCandidates(uint32_t pc, std::vector<RegionRecord>& out) noexcept {
    out.clear();
    std::vector<DiskCache::Entry> entries;
    disk_->Candidates(pc, entries);
    std::vector<uint8_t> body;
    uint64_t bad = 0;
    for (const DiskCache::Entry& e : entries) {
        RegionRecord r;
        if (disk_->ReadBody(e, body) && ParseRecord(body.data(), body.size(), r) && r.entryPc == pc &&
            r.requestHash == e.requestHash)
            out.push_back(std::move(r));
        else
            ++bad;
    }
    if (bad) {
        std::lock_guard<std::mutex> lock(statsMu_);
        diskRejected_ += bad;
    }
}

const RegionRecord* Runtime::PickLocked(uint32_t pc, const std::vector<RegionRecord>& cands,
                                        bool tier2Only) noexcept {
    if (cands.empty()) return nullptr;
    uint64_t want = 0;
    bool filter = false;
    if (!tier2Only && cands.size() > 1) {
        // Several versions of the code at this pc: try those whose hash matches memory under the default options
        // first (a cheap discovery instead of a word comparison per candidate).
        frontend::RegionShape shape;
        if (frontend::DiscoverRegion(bus_, pc, frontend::RegionOptions{}, shape)) {
            want = shape.contentHash;
            filter = true;
        }
    }
    uint64_t rejected = 0;
    const RegionRecord* found = nullptr;
    // Prefer Tier 2 records over Tier 1 records when both match current memory & GQR/SDA assumptions.
    const int maxPass = tier2Only ? 1 : 2;
    for (int t2Pass = 0; t2Pass < maxPass && !found; ++t2Pass) {
        const bool wantTier2 = (t2Pass == 0);
        for (int pass = filter ? 0 : 1; pass < 2 && !found; ++pass) {
            for (const RegionRecord& r : cands) {
                if (r.tier2 != wantTier2) continue;
                if (filter) {
                    const uint64_t expected =
                        wantTier2 ? Tier2RequestHash(r.gqrMask ? GqrRequestHash(want, r.gqrMask, r.gqrAssumed) : want,
                                                     r.sdaMask, r.sdaAssumed)
                                  : want;
                    if ((pass == 0) != (r.requestHash == expected)) continue;
                }
                if (!GqrHoldsLocked(r.gqrMask, r.gqrAssumed)) continue;  // compiled under other GQR values (gqr.h)
                if (!SdaHoldsLocked(r.sdaMask, r.sdaAssumed)) continue;  // compiled under other r2/r13 values
                if (RecordMatches(bus_, r)) {
                    found = &r;
                    break;
                }
                ++rejected;
            }
        }
    }
    if (rejected) {
        std::lock_guard<std::mutex> lock(statsMu_);
        diskRejected_ += rejected;
    }
    return found;
}

Region* Runtime::InstallLocked(const RegionRecord& rec, bool* full) noexcept {
    *full = false;
    const uint32_t canon = guest::Canonical(rec.entryPc);
    if (pcMap_.Find(canon) != FlatMap::kNone || FindHookLocked(canon)) return nullptr;
    if (arenaFull_) {
        *full = true;
        return nullptr;
    }
    if (!RecordMatches(bus_, rec) || !GqrHoldsLocked(rec.gqrMask, rec.gqrAssumed) ||
        !SdaHoldsLocked(rec.sdaMask, rec.sdaAssumed))
        return nullptr;
    if (HookInRangesLocked(rec.code)) return nullptr;  // it may have inlined a call to a pc hooked since (frontend.h)
    const uint32_t validity = exec_->AllocData(1, 1);
    if (validity == ExecMemory::kNoSpace) {
        *full = true;
        return nullptr;
    }
    __atomic_store_n(exec_->Data(validity), uint8_t{1}, __ATOMIC_RELEASE);
    uint32_t promoteCounter = 0;
    if (!rec.tier2 && options_.tier2 && options_.tier2Threshold > 0) {
        bool needsCounter = false;
        for (const PortableReloc& pr : rec.native.relocs) {
            if (pr.cls == PClass::PromoteCounter) {
                needsCounter = true;
                break;
            }
        }
        if (needsCounter) {
            promoteCounter = exec_->AllocData(4, 4);
            if (promoteCounter == ExecMemory::kNoSpace) {
                *full = true;
                return nullptr;
            }
            const uint32_t initThr =
                rec.hasLoop ? std::max<uint32_t>(16u, options_.tier2Threshold / 8u) : options_.tier2Threshold;
            __atomic_store_n(reinterpret_cast<uint32_t*>(exec_->Data(promoteCounter)), initThr, __ATOMIC_RELEASE);
        }
    }
    Placement at;
    at.exec = exec_.get();
    at.stubs = stubs_;
    at.validity = validity;
    at.linkSlot = &LinkSlotCallback;
    at.linkSlotUser = this;
    at.tier2 = rec.tier2 || (options_.tier2 && options_.tier2Threshold == 0);
    at.promoteCounter = promoteCounter;
    uint32_t offset = 0;
    uint32_t coldOffset = 0;
    if (!Place(rec.native, at, &offset, full, nullptr, &coldOffset)) return nullptr;
    const uint32_t id = NewRegionLocked();
    Region& r = *regions_[id];
    r.entryPc = rec.entryPc;
    r.canon = canon;
    r.codeOffset = offset;
    r.validity = validity;
    r.tier2 = rec.tier2;
    r.unspecGqrMask = rec.unspecGqrMask;
    r.unspecSdaMask = rec.unspecSdaMask;
    GqrDependLocked(r, rec.gqrMask);
    SdaDependLocked(r, rec.sdaMask);
    RegisterLocked(id, rec.code);
    PerfMapAdd(exec_->Executable(offset), rec.native.bytes.size(), rec.tier2 ? "poyo_t2" : "poyo", rec.entryPc);
    if (!rec.native.coldBytes.empty())
        PerfMapAdd(exec_->Executable(coldOffset), rec.native.coldBytes.size(), "poyo_cold", rec.entryPc);
    return &r;
}

Region* Runtime::InstallTier2Locked(const RegionRecord& rec, bool* full) noexcept {
    *full = false;
    if (!rec.tier2) return nullptr;
    const uint32_t canon = guest::Canonical(rec.entryPc);
    if (FindHookLocked(canon)) return nullptr;
    const uint32_t existingId = pcMap_.Find(canon);
    if (existingId != FlatMap::kNone && regions_[existingId]->tier2) return nullptr;
    if (arenaFull_) {
        *full = true;
        return nullptr;
    }
    if (!RecordMatches(bus_, rec) || !GqrHoldsLocked(rec.gqrMask, rec.gqrAssumed) ||
        !SdaHoldsLocked(rec.sdaMask, rec.sdaAssumed))
        return nullptr;
    if (HookInRangesLocked(rec.code)) return nullptr;
    const uint32_t validity = exec_->AllocData(1, 1);
    if (validity == ExecMemory::kNoSpace) {
        *full = true;
        return nullptr;
    }
    __atomic_store_n(exec_->Data(validity), uint8_t{1}, __ATOMIC_RELEASE);
    Placement at;
    at.exec = exec_.get();
    at.stubs = stubs_;
    at.validity = validity;
    at.linkSlot = &LinkSlotCallback;
    at.linkSlotUser = this;
    at.tier2 = true;
    at.promoteCounter = 0;
    uint32_t offset = 0;
    uint32_t coldOffset = 0;
    if (!Place(rec.native, at, &offset, full, nullptr, &coldOffset)) return nullptr;
    if (existingId != FlatMap::kNone) KillLocked(existingId);
    const uint32_t id = NewRegionLocked();
    Region& r = *regions_[id];
    r.entryPc = rec.entryPc;
    r.canon = canon;
    r.codeOffset = offset;
    r.validity = validity;
    r.tier2 = true;
    GqrDependLocked(r, rec.gqrMask);
    SdaDependLocked(r, rec.sdaMask);
    RegisterLocked(id, rec.code);
    ++counters_.tier2Promoted;
    ++counters_.nativeRegions;
    PerfMapAdd(exec_->Executable(offset), rec.native.bytes.size(), "poyo_t2", rec.entryPc);
    if (!rec.native.coldBytes.empty())
        PerfMapAdd(exec_->Executable(coldOffset), rec.native.coldBytes.size(), "poyo_t2_cold", rec.entryPc);
    return &r;
}

Region* Runtime::LoadFromDiskLocked(uint32_t pc, bool* full) noexcept {
    *full = false;
    if (!disk_->HasPc(pc)) return nullptr;
    std::vector<RegionRecord> cands;
    ReadCandidates(pc, cands);
    const RegionRecord* rec = PickLocked(pc, cands, /*tier2Only=*/DirectTier2ActiveLocked());
    if (!rec) return nullptr;
    Region* r = InstallLocked(*rec, full);
    if (r) {
        ++counters_.diskLoaded;
        ++counters_.nativeRegions;
    }
    return r;
}

bool Runtime::MakeRecord(const ir::Function& f, const frontend::RegionOptions& opt, uint64_t requestHash,
                         const backend::CompiledCode& code, ExecMemory& exec, const backend::StubOffsets& stubs,
                         uint32_t validity, frontend::RegionShape&& shape, RegionRecord& out,
                         uint32_t (*linkSlot)(void*, uint32_t) noexcept, void* linkSlotUser, uint32_t promoteCounter,
                         bool tier2, bool hasLoop) noexcept {
    if (shape.contentHash != f.contentHash || !SameRanges(shape.code, f.code) || shape.code.empty()) return false;
    for (const ir::CodeRange& c : shape.code)
        if (c.end <= c.start) return false;  // wraps the address space
    Placement at;
    at.exec = &exec;
    at.stubs = stubs;
    at.validity = validity;
    at.linkSlot = linkSlot;
    at.linkSlotUser = linkSlotUser;
    at.tier2 = tier2;
    at.promoteCounter = promoteCounter;
    if (!MakePortable(code, at, out.native)) return false;
    out.entryPc = f.entryPc;
    out.gqrMask = f.gqrMask;
    for (uint32_t n = 0; n < 8; ++n) out.gqrAssumed[n] = (f.gqrMask >> n) & 1u ? f.gqrAssumed[n] : 0u;
    out.sdaMask = f.sdaMask;
    for (uint32_t k = 0; k < 2; ++k) out.sdaAssumed[k] = (f.sdaMask >> k) & 1u ? f.sdaAssumed[k] : 0u;
    out.tier2 = tier2;
    out.hasLoop = hasLoop;
    uint64_t req = f.gqrMask ? GqrRequestHash(requestHash, f.gqrMask, f.gqrAssumed) : requestHash;
    if (tier2) req = Tier2RequestHash(req, out.sdaMask, out.sdaAssumed);
    out.requestHash = req;
    out.contentHash = f.contentHash;
    out.options = opt;
    out.code = std::move(shape.code);
    out.words = std::move(shape.words);
    return true;
}

void Runtime::Persist(const RegionRecord& rec) noexcept {
    if (!disk_) return;
    std::vector<uint8_t> body;
    SerializeRecord(rec, body);
    disk_->Put(rec.entryPc, rec.requestHash, std::move(body));
    std::lock_guard<std::mutex> lock(statsMu_);
    ++diskStored_;
}

void Runtime::FlushDiskCache() noexcept {
    if (disk_) disk_->Flush();
}

CompileStats Runtime::GetCompileStats() const noexcept {
    CompileStats s;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        s.compiled = counters_.nativeRegions - counters_.diskLoaded;
        s.precompiled = counters_.precompiled;
        s.diskLoaded = counters_.diskLoaded;
        s.unportable = counters_.unportable;
        s.precompileSkipped = counters_.precompileSkipped;
        s.tier2Promoted = counters_.tier2Promoted;
    }
    {
        std::lock_guard<std::mutex> lock(statsMu_);
        s.diskRejected = diskRejected_;
        s.diskStored = diskStored_;
        s.unportable += unportableWorker_;
    }
    s.diskCache = disk_ != nullptr;
    if (disk_) s.diskEntries = disk_->stats().entries;
    return s;
}

// ---------------------------------------------------------------------------------------------------------------
// Precompile workers

void Runtime::Precompile(const uint32_t* pcs, size_t count) noexcept {
    if (count == 0) return;
    std::lock_guard<std::mutex> lock(poolMu_);
    if (poolStop_) return;
    for (size_t i = 0; i < count; ++i)
        if (!(pcs[i] & 3u) && guest::IsFetchable(pcs[i])) jobs_.push_back(pcs[i]);
    StartWorkersLocked();
    poolWake_.notify_all();
}

void Runtime::WaitForPrecompile() noexcept {
    std::unique_lock<std::mutex> lock(poolMu_);
    poolIdle_.wait(lock, [&] { return (jobs_.empty() && tier2Jobs_.empty() && busy_ == 0) || workers_.empty(); });
}

void Runtime::PromoteFromCode(State&, uint32_t pc) noexcept {
    if (!options_.tier2 || !backend_) return;
    const uint32_t canon = guest::Canonical(pc) & ~3u;
    std::lock_guard<std::mutex> lock(poolMu_);
    if (poolStop_) return;
    const uint32_t gen = reclaimGen_.load(std::memory_order_acquire);
    if (gen != tier2Gen_) {
        tier2Queued_.Clear();
        tier2Gen_ = gen;
    }
    if (tier2Queued_.Find(canon) != FlatMap::kNone) return;
    tier2Queued_.Set(canon, 1);
    tier2Jobs_.push_back(pc);
    StartWorkersLocked();
    poolWake_.notify_one();
}

void Runtime::StartWorkersLocked() noexcept {
    if (!workers_.empty()) return;
    uint32_t n = options_.compileThreads;
    if (n == 0) {
        const uint32_t hw = std::thread::hardware_concurrency();
        n = hw > 1 ? hw - 1 : 1;
    }
    n = std::min<uint32_t>(n, 16);
    for (uint32_t i = 0; i < n; ++i) workerState_.push_back(std::make_unique<Worker>());
    for (uint32_t i = 0; i < n; ++i) {
        Worker* w = workerState_[i].get();
        workers_.emplace_back([this, w] { WorkerLoop(w); });
    }
}

void Runtime::StopWorkers() noexcept {
    {
        std::lock_guard<std::mutex> lock(poolMu_);
        poolStop_ = true;
        jobs_.clear();
        tier2Jobs_.clear();
        tier2Queued_.Clear();
    }
    poolWake_.notify_all();
    for (std::thread& t : workers_) t.join();
    std::lock_guard<std::mutex> lock(poolMu_);
    workers_.clear();
    workerState_.clear();
    poolIdle_.notify_all();
}

void Runtime::WorkerLoop(Worker* w) noexcept {
    std::unique_lock<std::mutex> lock(poolMu_);
    constexpr uint32_t kMaxTier2Workers = 2;
    for (;;) {
        poolWake_.wait(lock, [&] {
            return poolStop_ || !jobs_.empty() || (!tier2Jobs_.empty() && tier2Busy_ < kMaxTier2Workers);
        });
        if (poolStop_) break;
        const bool isTier2 = !tier2Jobs_.empty() && tier2Busy_ < kMaxTier2Workers;
        uint32_t pc = 0;
        if (isTier2) {
            pc = tier2Jobs_.front();
            tier2Jobs_.pop_front();
            ++tier2Busy_;
        } else {
            pc = jobs_.front();
            jobs_.pop_front();
        }
        ++busy_;
        lock.unlock();
        if (isTier2)
            PromoteOne(*w, pc);
        else
            PrecompileOne(*w, pc);
        lock.lock();
        if (isTier2) {
            --tier2Busy_;
            if (!tier2Jobs_.empty()) poolWake_.notify_one();
        }
        --busy_;
        if (jobs_.empty() && tier2Jobs_.empty() && busy_ == 0) poolIdle_.notify_all();
    }
}

struct Runtime::Snapshot {
    struct CalleePrefix {
        uint32_t pc = 0;
        uint32_t count = 0;
        uint32_t words[16] = {};
    };
    std::vector<uint8_t> bytes;
    Bus bus;
    uint32_t from = 0;
    uint32_t to = 0;
    std::vector<uint32_t> hooks;        // canonical hooked pcs, sorted (WithHooks)
    std::vector<CalleePrefix> callees;  // 16-word prefixes of direct branch/call targets outside [from, to)

    static bool ReadWord(void* u, uint32_t addr, uint32_t* outWord) noexcept {
        const auto& s = *static_cast<const Snapshot*>(u);
        if (addr >= s.from && s.to - s.from >= 4u && addr <= s.to - 4u) {
            *outWord = BusRead32(s.bus, addr);
            return true;
        }
        if (s.callees.empty() || (addr & 3u) != 0) return false;
        auto it = std::upper_bound(s.callees.begin(), s.callees.end(), addr,
                                   [](uint32_t a, const CalleePrefix& c) { return a < c.pc; });
        if (it == s.callees.begin()) return false;
        --it;
        const uint32_t idx = (addr - it->pc) >> 2;
        if (idx < it->count) {
            *outWord = it->words[idx];
            return true;
        }
        return false;
    }
};

bool Runtime::SnapshotLocked(uint32_t pc, const frontend::RegionOptions& opt, frontend::RegionShape& shape,
                             Snapshot& snap, bool* present, bool allowTier1) noexcept {
    const uint32_t canon = guest::Canonical(pc);
    const uint32_t id = pcMap_.Find(canon);
    *present = FindHookLocked(canon) != nullptr ||
               (!allowTier1 && stagedMap_.Find(canon) != FlatMap::kNone) ||
               (id != FlatMap::kNone && (!allowTier1 || regions_[id]->tier2));
    if (*present) return false;
    snap.hooks = hookPcs_;
    if (!frontend::DiscoverRegion(bus_, pc, WithHooks(opt, snap.hooks), shape) || shape.code.empty()) return false;
    // The span of the decoded words with a margin, in one window-contiguous piece (else: no snapshot).
    constexpr uint32_t kMargin = 256;
    constexpr uint32_t kMaxSpan = 16u << 20;
    const uint32_t lo = shape.code.front().start, hi = shape.code.back().end;
    if (hi <= lo || hi - lo > kMaxSpan) return false;
    const uint32_t from = (lo & layout::kWindowMask) >= kMargin ? lo - kMargin : lo;
    const uint32_t to = (hi & layout::kWindowMask) <= layout::kWindowMask - kMargin ? hi + kMargin : hi;
    if (to <= from || ((to - 1) & layout::kWindowMask) < (from & layout::kWindowMask)) return false;
    snap.from = from;
    snap.to = to;
    snap.bytes.resize(to - from);
    memory_->Read(from, snap.bytes.data(), to - from);
    snap.bus = Bus{};
    // BusRead32(bus, a) reads base + (a & mask): place `from` at the start of the copy.
    snap.bus.base = reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(snap.bytes.data()) -
                                               (from & layout::kWindowMask));
    // Capture 16-word prefixes of direct branch/call targets outside [from, to) so EliminateDeadCallStores works
    // identically in worker compiles as in on-demand compiles.
    snap.callees.clear();
    if (options_.tier2) {
        std::vector<uint32_t> targets;
        size_t wi = 0;
        for (const ir::CodeRange& cr : shape.code) {
            for (uint32_t a = cr.start; a != cr.end && wi < shape.words.size(); a += 4u, ++wi) {
                const uint32_t w = shape.words[wi];
                const uint32_t op = w >> 26;
                uint32_t target = 0;
                if (op == 18u) {
                    int32_t li = static_cast<int32_t>(w & 0x03FFFFFCu);
                    if (li & 0x02000000) li |= ~0x03FFFFFF;
                    target = (w & 2u) ? static_cast<uint32_t>(li) : (a + static_cast<uint32_t>(li));
                } else if (op == 16u) {
                    const int32_t bd = static_cast<int32_t>(static_cast<int16_t>(w & 0xFFFCu));
                    target = (w & 2u) ? static_cast<uint32_t>(bd) : (a + static_cast<uint32_t>(bd));
                } else {
                    continue;
                }
                if (target >= from && to - from >= 64u && target <= to - 64u) continue;
                if (!guest::IsRam(target) || InSortedHooks(&snap.hooks, target)) continue;
                targets.push_back(target);
            }
        }
        if (!targets.empty()) {
            std::sort(targets.begin(), targets.end());
            targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
            snap.callees.reserve(targets.size());
            for (uint32_t t : targets) {
                Snapshot::CalleePrefix cp;
                cp.pc = t;
                for (uint32_t k = 0; k < 16u; ++k) {
                    const uint32_t addr = t + k * 4u;
                    if (!guest::IsRam(addr)) break;
                    cp.words[k] = BusRead32(bus_, addr);
                    cp.count = k + 1u;
                }
                if (cp.count > 0) snap.callees.push_back(cp);
            }
        }
    }
    return true;
}

// A worker's build options: its discovery's inlining decisions (RegionShape::inlinedCalls, made under the lock on
// real memory), so the build from the snapshot, which holds the region's words only, probes no other callee.
static frontend::RegionOptions BuildOptions(frontend::RegionOptions o, const frontend::RegionShape& shape) noexcept {
    o.inlineSites = &shape.inlinedCalls;
    return o;
}

int Runtime::CompileToRecord(Worker& w, uint32_t pc, RegionRecord& out) noexcept {
    frontend::RegionOptions opt;
    const ir::TargetRegs& target = backend_->Target();
    std::string error;
    uint64_t requestHash = 0;
    for (bool first = true;; first = false) {
        frontend::RegionShape shape;
        Snapshot snap;
        ir::GqrAssumption assume;
        ir::SdaAssumption sdaAssume;
        bool directTier2 = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            bool present = false;
            if (!SnapshotLocked(pc, opt, shape, snap, &present)) return present ? 0 : -1;
            assume = GqrAssumptionLocked();  // InstallLocked rejects the record if these no longer hold
            sdaAssume = SdaAssumptionLocked();
            directTier2 = DirectTier2ActiveLocked();
        }
        ir::Function f;
        if (!frontend::BuildRegion(snap.bus, pc, WithHooks(BuildOptions(opt, shape), snap.hooks), f, &error)) return -1;
        if (f.contentHash != shape.contentHash || !SameRanges(f.code, shape.code)) return -1;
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
        const bool usesSda = rawSdaMask != 0;
        if (directTier2) {
            bool specChanged = false;
            if (ir::SpecializeGqr(f, assume) > 0) {
                ir::LowerFloatPsqK(f);
                specChanged = true;
            }
            if (ir::SpecializeSda(f, sdaAssume) > 0) specChanged = true;
            if (ir::EliminateDeadCallStores(f, &Snapshot::ReadWord, &snap,
                                            snap.hooks.empty() ? nullptr : &InSortedHooks,
                                            snap.hooks.empty() ? nullptr : &snap.hooks) > 0)
                specChanged = true;
            ir::RunTier2Passes(f, specChanged);
        } else {
            if (ir::SpecializeGqr(f, assume) > 0 && ir::LowerFloatPsqK(f)) {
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
            if (!Shrink(opt)) return -1;
            continue;
        }
        // The scratch arena never runs code: reset it before every compile so it stays within a single region's pages.
        w.exec->Reset(w.stubs.end);
        w.exec->ResetData(w.stubs.dataEnd);
        uint32_t validity = w.exec->AllocData(1, 1);
        uint32_t scratchLinkSlot = w.exec->AllocData(8, 8);
        bool hasLoop = false;
        uint32_t scratchPromote = 0;
        if (options_.tier2 && options_.tier2Threshold > 0) {
            bool hasCall = false;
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
                }
            }
            const bool trivialGetter = !hasLoop && !hasCall && !usesSda && f.blocks.size() == 1 && f.insts.size() < 24;
            if (!trivialGetter) scratchPromote = w.exec->AllocData(4, 4);
        }
        if (validity == ExecMemory::kNoSpace || scratchLinkSlot == ExecMemory::kNoSpace ||
            scratchPromote == ExecMemory::kNoSpace)
            return -1;
        *w.exec->Data(validity) = 1;
        auto scratchSlotFn = [](void* u, uint32_t) noexcept -> uint32_t {
            return *static_cast<const uint32_t*>(u);
        };
        backend::RegionEnv env;
        env.exec = w.exec.get();
        env.stubs = w.stubs;
        env.validityData = validity;
        env.gatherPipe = pipe_;  // as the engine's own compiles (records stay identical)
        env.targetArenaCapacity = exec_->codeCapacity();  // same branch forms as the engine's arena
        env.tier2 = directTier2;
        env.promoteCounter = scratchPromote;
        env.linkSlot = scratchSlotFn;
        env.linkSlotUser = &scratchLinkSlot;
        backend::CompiledCode code;
        if (!backend_->Compile(f, alloc, env, code, &error)) {
            if (!Shrink(opt)) return -1;
            continue;
        }
        if (!SameRanges(shape.code, f.code)) {
            shape.code = f.code;
            shape.words.clear();
            for (const ir::CodeRange& cr : shape.code) {
                for (uint32_t a = cr.start; a != cr.end; a += 4) {
                    uint32_t wWord = 0;
                    if (!Snapshot::ReadWord(&snap, a, &wWord)) return -1;
                    shape.words.push_back(wWord);
                }
            }
        }
        if (!MakeRecord(f, opt, requestHash, code, *w.exec, w.stubs, validity, std::move(shape), out, scratchSlotFn,
                        &scratchLinkSlot, scratchPromote, directTier2, hasLoop)) {
            std::lock_guard<std::mutex> lock(statsMu_);
            ++unportableWorker_;
            return -1;
        }
        out.unspecGqrMask = static_cast<uint8_t>(rawGqrMask & ~f.gqrMask);
        out.unspecSdaMask = static_cast<uint8_t>(rawSdaMask & ~f.sdaMask);
        return 1;
    }
}

bool Runtime::EnsureWorkerExec(Worker& w) noexcept {
    if (!w.tried) {
        w.tried = true;
        std::string error;
        const uint64_t scratchCode = std::min(exec_->codeCapacity(), kScratchCode);
        const uint64_t scratchData = std::min(exec_->dataCapacity(), kScratchData);
        w.exec = ExecMemory::Create(scratchCode, scratchData, &error);
        if (w.exec) {
            backend::RuntimeSymbols symbols;
            symbols.lookup = &PoyoRtLookup;
            symbols.hook = &PoyoRtHook;
            symbols.hookFallback = &PoyoRtHookFallback;
            symbols.gqrWrite = &PoyoRtGqrWrite;  // the same stub code, so the same helper offsets
            symbols.promote = &PoyoRtPromote;
            symbols.gatherPipe = pipe_;
            symbols.skipUnchangedCodeStores = true;
            if (!backend_->EmitStubs(*w.exec, symbols, w.stubs, &error) || !SameStubs(w.stubs, stubs_)) w.exec.reset();
        }
    }
    return w.exec != nullptr;
}

int Runtime::CompileTier2ToRecord(Worker& w, uint32_t pc, RegionRecord& out) noexcept {
    frontend::RegionOptions opt;
    const ir::TargetRegs& target = backend_->Target();
    std::string error;
    uint64_t requestHash = 0;
    for (bool first = true;; first = false) {
        frontend::RegionShape shape;
        Snapshot snap;
        ir::GqrAssumption assume;
        ir::SdaAssumption sdaAssume;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            bool present = false;
            if (!SnapshotLocked(pc, opt, shape, snap, &present, /*allowTier1=*/true)) return present ? 0 : -1;
            assume = GqrAssumptionLocked();
            sdaAssume = SdaAssumptionLocked();
        }
        ir::Function f;
        if (!frontend::BuildRegion(snap.bus, pc, WithHooks(BuildOptions(opt, shape), snap.hooks), f, &error)) return -1;
        if (f.contentHash != shape.contentHash || !SameRanges(f.code, shape.code)) return -1;
        if (first) requestHash = f.contentHash;
#if !defined(NDEBUG)
        if (!ir::Verify(f, &error)) Fatal("PoyoPC: Tier 2 region at %08X does not verify: %s", pc, error.c_str());
#endif
        ir::RunDefaultPasses(f, /*fuse=*/false);
        if (ir::SpecializeGqr(f, assume) > 0) ir::LowerFloatPsqK(f);
        ir::SpecializeSda(f, sdaAssume);
        ir::EliminateDeadCallStores(f, &Snapshot::ReadWord, &snap,
                                    snap.hooks.empty() ? nullptr : &InSortedHooks,
                                    snap.hooks.empty() ? nullptr : &snap.hooks);
        ir::RunTier2Passes(f);
#if !defined(NDEBUG)
        if (!ir::Verify(f, &error))
            Fatal("PoyoPC: Tier 2 optimized region at %08X does not verify: %s", pc, error.c_str());
#endif
        ir::Allocation alloc;
        if (!ir::Allocate(f, target, alloc, &error)) {
            if (!Shrink(opt)) return -1;
            continue;
        }
        w.exec->Reset(w.stubs.end);
        w.exec->ResetData(w.stubs.dataEnd);
        uint32_t validity = w.exec->AllocData(1, 1);
        uint32_t scratchLinkSlot = w.exec->AllocData(8, 8);
        if (validity == ExecMemory::kNoSpace || scratchLinkSlot == ExecMemory::kNoSpace) return -1;
        *w.exec->Data(validity) = 1;
        auto scratchSlotFn = [](void* u, uint32_t) noexcept -> uint32_t {
            return *static_cast<const uint32_t*>(u);
        };
        backend::RegionEnv env;
        env.exec = w.exec.get();
        env.stubs = w.stubs;
        env.validityData = validity;
        env.gatherPipe = pipe_;
        env.targetArenaCapacity = exec_->codeCapacity();
        env.tier2 = true;
        env.promoteCounter = 0;
        env.linkSlot = scratchSlotFn;
        env.linkSlotUser = &scratchLinkSlot;
        backend::CompiledCode code;
        if (!backend_->Compile(f, alloc, env, code, &error)) {
            if (!Shrink(opt)) return -1;
            continue;
        }
        if (!SameRanges(shape.code, f.code)) {
            shape.code = f.code;
            shape.words.clear();
            for (const ir::CodeRange& cr : shape.code) {
                for (uint32_t a = cr.start; a != cr.end; a += 4) {
                    uint32_t wWord = 0;
                    if (!Snapshot::ReadWord(&snap, a, &wWord)) return -1;
                    shape.words.push_back(wWord);
                }
            }
        }
        if (!MakeRecord(f, opt, requestHash, code, *w.exec, w.stubs, validity, std::move(shape), out, scratchSlotFn,
                        &scratchLinkSlot, 0, true)) {
            std::lock_guard<std::mutex> lock(statsMu_);
            ++unportableWorker_;
            return -1;
        }
        return 1;
    }
}

void Runtime::PromoteOne(Worker& w, uint32_t pc) noexcept {
    if (!backend_ || !options_.tier2) return;
    const uint32_t canon = guest::Canonical(pc);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (FindHookLocked(canon)) return;
        const uint32_t id = pcMap_.Find(canon);
        if (id != FlatMap::kNone && regions_[id]->tier2) return;
    }
    // Check disk cache for an already-persisted Tier 2 record first.
    std::vector<RegionRecord> cands;
    if (disk_ && disk_->HasPc(pc)) ReadCandidates(pc, cands);
    if (!cands.empty()) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (const RegionRecord* rec = PickLocked(pc, cands, /*tier2Only=*/true)) {
            bool full = false;
            if (InstallTier2Locked(*rec, &full)) {
                ++counters_.diskLoaded;
                return;
            }
        }
    }
    if (!EnsureWorkerExec(w)) return;
    RegionRecord rec;
    if (CompileTier2ToRecord(w, pc, rec) <= 0) return;
    bool installed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        bool full = false;
        installed = InstallTier2Locked(rec, &full) != nullptr;
    }
    if (installed) Persist(rec);
}

void Runtime::PrecompileOne(Worker& w, uint32_t pc) noexcept {
    const uint32_t canon = guest::Canonical(pc);
    const auto skip = [&] {
        std::lock_guard<std::mutex> lock(mutex_);
        ++counters_.precompileSkipped;
    };
    if (!backend_) {
        // IR mode: discover + snapshot under the lock, build outside, register under the lock if nothing appeared
        // meanwhile and the words held.
        frontend::RegionShape shape;
        Snapshot snap;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            bool present = false;
            if (!SnapshotLocked(pc, frontend::RegionOptions{}, shape, snap, &present)) {
                ++counters_.precompileSkipped;
                return;
            }
        }
        auto f = std::make_unique<ir::Function>();
        if (!frontend::BuildRegion(snap.bus, pc, WithHooks(BuildOptions({}, shape), snap.hooks), *f) ||
            f->contentHash != shape.contentHash)
            return skip();
        ir::RunDefaultPasses(*f);
        RegionRecord words;
        words.entryPc = pc;
        words.code = std::move(shape.code);
        words.words = std::move(shape.words);
        std::lock_guard<std::mutex> lock(mutex_);
        if (pcMap_.Find(canon) != FlatMap::kNone || FindHookLocked(canon) || !RecordMatches(bus_, words) ||
            HookInRangesLocked(words.code)) {  // a pc hooked since the snapshot: the region would run past it
            ++counters_.precompileSkipped;
            return;
        }
        const uint32_t id = NewRegionLocked();
        Region& r = *regions_[id];
        r.entryPc = pc;
        r.canon = canon;
        r.fn = std::move(f);
        r.alive.store(1, std::memory_order_release);
        RegisterLocked(id, r.fn->code);
        ++counters_.irRegions;
        ++counters_.precompiled;
        return;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (pcMap_.Find(canon) != FlatMap::kNone || stagedMap_.Find(canon) != FlatMap::kNone ||
            FindHookLocked(canon)) {
            ++counters_.precompileSkipped;
            return;
        }
    }
    // Disk first: read the candidates outside the lock, match and install under it.
    std::vector<RegionRecord> cands;
    if (disk_ && disk_->HasPc(pc)) ReadCandidates(pc, cands);
    RegionRecord compiledRec;
    bool compiled = false;
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (attempt == 1) {
            if (!EnsureWorkerExec(w)) {
                // No private arena: compile on this thread under the engine lock (the guest's own path).
                std::lock_guard<std::mutex> lock(mutex_);
                if (pcMap_.Find(canon) == FlatMap::kNone && stagedMap_.Find(canon) == FlatMap::kNone &&
                    !FindHookLocked(canon) && FindOrBuildLocked(pc, true))
                    ++counters_.precompiled;
                else
                    ++counters_.precompileSkipped;
                return;
            }
            const int result = CompileToRecord(w, pc, compiledRec);
            if (result <= 0) return skip();  // present already, or not portable: the on-demand path handles it
            compiled = true;
        }
        if (attempt == 0 && cands.empty()) continue;
        bool installed = false, present = false, shouldPersist = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const bool wantT2 = DirectTier2ActiveLocked();
            present = pcMap_.Find(canon) != FlatMap::kNone || stagedMap_.Find(canon) != FlatMap::kNone ||
                      FindHookLocked(canon);
            const RegionRecord* rec = present ? nullptr
                                              : attempt == 0 ? PickLocked(pc, cands, wantT2)
                                                             : (wantT2 && !compiledRec.tier2 ? nullptr : &compiledRec);
            shouldPersist = compiled && (!wantT2 || compiledRec.tier2);
            if (rec) {
                if (options_.tier2 && options_.tier2Threshold == 0) {
                    // Stage in RAM until first execution so only executed regions enter the executable arena, packed
                    // contiguously in execution order without cold Precompile scatter.
                    if (RecordMatches(bus_, *rec) && GqrHoldsLocked(rec->gqrMask, rec->gqrAssumed) &&
                        SdaHoldsLocked(rec->sdaMask, rec->sdaAssumed) && !HookInRangesLocked(rec->code)) {
                        const uint32_t sidx = static_cast<uint32_t>(staged_.size());
                        staged_.push_back(std::make_unique<RegionRecord>(*rec));
                        stagedMap_.Set(canon, sidx);
                        installed = true;
                        ++counters_.nativeRegions;
                        if (attempt == 0)
                            ++counters_.diskLoaded;
                        else
                            ++counters_.precompiled;
                    }
                } else {
                    bool full = false;
                    Region* r = InstallLocked(*rec, &full);
                    if (!r && full && active_.load(std::memory_order_seq_cst) == 0) {
                        ReclaimLocked();  // no compiled frame anywhere: make room now
                        r = InstallLocked(*rec, &full);
                    }
                    if (!r && full) {
                        arenaFull_ = true;  // the next guest dispatch reclaims at a safe point
                        reclaimPending_ = true;
                    }
                    if (r) {
                        installed = true;
                        ++counters_.nativeRegions;
                        if (attempt == 0)
                            ++counters_.diskLoaded;
                        else
                            ++counters_.precompiled;
                    }
                }
            }
            if (!installed && (present || attempt == 1)) ++counters_.precompileSkipped;
        }
        if (shouldPersist) Persist(compiledRec);
        if (installed || present) return;
    }
}

std::string DiskCacheDirectory(const Engine& engine) {
    const DiskCache* d = static_cast<const Runtime&>(engine).diskCache();
    return d ? d->path() : std::string();
}

uint64_t DiskCacheFingerprint(const Engine& engine) noexcept {
    const DiskCache* d = static_cast<const Runtime&>(engine).diskCache();
    return d ? d->fingerprint() : 0;
}

}  // namespace poyopc::rt

extern "C" void PoyoRtPromote(poyopc::State* s, uint32_t pc) noexcept {
    auto* e = reinterpret_cast<poyopc::rt::Entry*>(s->scratch[poyopc::abi::kSlotRuntime]);
    e->rt->PromoteFromCode(*s, pc);
}
