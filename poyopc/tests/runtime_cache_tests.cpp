// Disk cache and Precompile on synthetic code: round trips (compile -> persist -> new engine -> load -> same results),
// invalidation of loaded / precompiled regions, misses on changed words, forged hash collisions, corrupt files, record
// fuzzing, IR mode.
#include "runtime_cache_test_util.h"

#include "base/hash.h"
#include "mem/exec_memory.h"
#include "runtime/portable.h"

#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>

using namespace rt_test;
using namespace cache_test;
using poyopc::CompileStats;
using poyopc::EngineOptions;
using poyopc::ExitKind;
using poyopc::State;

namespace {

constexpr uint32_t kOrg = 0x80010000u, kData = 0x80400000u;
constexpr uint32_t kF = 0x80020000u;

void LoadSum(Machine& m, int32_t k = 7) {
    m.Load(SumMain(kOrg, kData));
    m.Load(SumHelper(kOrg, k));
}

std::unique_ptr<Machine> NativeMachine(const std::string& dir, uint32_t threads = 0) {
    auto m = Machine::Create(Mode::Native, CacheOptions(dir, threads));
    return m->native ? std::move(m) : nullptr;
}

std::string PackPath(const poyopc::Engine& e) { return poyopc::rt::DiskCacheDirectory(e) + "/pack"; }
std::string IndexPath(const poyopc::Engine& e) { return poyopc::rt::DiskCacheDirectory(e) + "/index"; }

std::vector<uint8_t> ReadAll(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}
void WriteAll(const std::string& path, const std::vector<uint8_t>& d) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(d.data()), static_cast<std::streamsize>(d.size()));
}

// Persists the Sum program's regions into dir with a first engine; returns its compile count.
uint64_t Populate(const std::string& dir, int32_t k = 7) {
    auto a = NativeMachine(dir);
    if (!a) return 0;
    LoadSum(*a, k);
    CHECK_EQ(CallR3(*a->engine, kOrg, 20), SumExpected(20, k));
    a->engine->FlushDiskCache();
    return a->engine->GetCompileStats().compiled;
}

}  // namespace

TEST(RuntimeCache_RoundTrip) {
    TempDir dir;
    auto a = NativeMachine(dir.path());
    if (!a) return;  // no native backend on this host: nothing to cache
    LoadSum(*a);
    State sa = NewState();
    sa.gpr[3] = 50;
    REQUIRE(a->engine->Call(sa, kOrg).kind == ExitKind::Returned);
    CHECK_EQ(sa.gpr[3], SumExpected(50, 7));
    a->engine->FlushDiskCache();
    const CompileStats ca = a->engine->GetCompileStats();
    CHECK(ca.diskCache);
    CHECK(ca.compiled >= 2);
    CHECK_EQ(ca.diskLoaded, 0u);
    CHECK_EQ(ca.diskStored, ca.compiled);
    CHECK_EQ(ca.unportable, 0u);

    auto b = NativeMachine(dir.path());
    LoadSum(*b);
    State sb = NewState();
    sb.gpr[3] = 50;
    REQUIRE(b->engine->Call(sb, kOrg).kind == ExitKind::Returned);
    const CompileStats cb = b->engine->GetCompileStats();
    CHECK_EQ(cb.compiled, 0u);
    CHECK_EQ(cb.diskLoaded, ca.compiled);
    CHECK_EQ(cb.diskEntries, ca.compiled);
    std::string diff;
    CHECK_MSG(SameState(sa, sb, &diff), "%s", diff.c_str());
    // Memory: both engines stored the same partial sums; the reference interpreter agrees.
    State sr = NewState();
    sr.gpr[3] = 50;
    b->RefCall(sr, kOrg);
    CHECK_MSG(SameState(sr, sb, &diff), "%s", diff.c_str());
    CHECK_MSG(SameMemory(*b, kData, 51 * 4, &diff), "%s", diff.c_str());
    for (uint32_t i = 0; i <= 50; ++i) CHECK_EQ(a->Read32(kData + 4 * i), b->Read32(kData + 4 * i));
}

TEST(RuntimeCache_NoDirectoryNoCache) {
    auto m = Machine::Create(Mode::Native);
    CHECK(!m->engine->GetCompileStats().diskCache);
    CHECK(poyopc::rt::DiskCacheDirectory(*m->engine).empty());
}

TEST(RuntimeCache_ChangedWordsMiss) {
    TempDir dir;
    auto a = NativeMachine(dir.path());
    if (!a) return;
    a->Write32(kF, LiR3(1));
    a->Write32(kF + 4, interp_test::kBlr);
    CHECK_EQ(CallR3(*a->engine, kF, 0), 1u);
    a->engine->FlushDiskCache();

    // Same pc, other words: the one candidate is read and rejected, the region compiled and persisted.
    auto b = NativeMachine(dir.path());
    b->Write32(kF, LiR3(2));
    b->Write32(kF + 4, interp_test::kBlr);
    CHECK_EQ(CallR3(*b->engine, kF, 0), 2u);
    CompileStats cb = b->engine->GetCompileStats();
    CHECK_EQ(cb.diskLoaded, 0u);
    CHECK_EQ(cb.diskRejected, 1u);
    CHECK_EQ(cb.compiled, 1u);
    b->engine->FlushDiskCache();

    // Two versions at the pc now: the one matching memory is chosen (DiscoverRegion filters by hash).
    for (int v : {1, 2}) {
        auto c = NativeMachine(dir.path());
        c->Write32(kF, LiR3(v));
        c->Write32(kF + 4, interp_test::kBlr);
        CHECK_EQ(CallR3(*c->engine, kF, 0), static_cast<uint32_t>(v));
        const CompileStats cc = c->engine->GetCompileStats();
        CHECK_EQ(cc.diskLoaded, 1u);
        CHECK_EQ(cc.compiled, 0u);
        CHECK_EQ(cc.diskRejected, 0u);
        CHECK_EQ(cc.diskEntries, 2u);
    }
}

TEST(RuntimeCache_ForgedCollisionRejected) {
    // A record whose key (pc, request hash) matches memory but whose words do not (what a hash collision would
    // look like) must never run: the words are compared before use.
    TempDir dir;
    auto a = NativeMachine(dir.path());
    if (!a) return;
    a->Write32(kF, LiR3(1));
    a->Write32(kF + 4, interp_test::kBlr);
    CHECK_EQ(CallR3(*a->engine, kF, 0), 1u);
    a->engine->FlushDiskCache();
    auto raw = OpenRaw(*a->engine);
    REQUIRE(raw != nullptr);
    std::vector<poyopc::rt::DiskCache::Entry> cands;
    raw->Candidates(kF, cands);
    REQUIRE(cands.size() == 1);
    std::vector<uint8_t> body;
    REQUIRE(raw->ReadBody(cands[0], body));
    poyopc::rt::RegionRecord rec;
    REQUIRE(poyopc::rt::ParseRecord(body.data(), body.size(), rec));
    CHECK_EQ(rec.words.size(), 2u);
    CHECK_EQ(rec.words[0], LiR3(1));

    // Memory of the victim engine: li r3, 3. Forge the li r3, 1 record's request hash to that region's hash.
    auto b = NativeMachine(dir.path());
    b->Write32(kF, LiR3(3));
    b->Write32(kF + 4, interp_test::kBlr);
    poyopc::frontend::RegionShape shape;
    REQUIRE(poyopc::frontend::DiscoverRegion(b->mem().MakeBus(), kF, {}, shape));
    poyopc::rt::RegionRecord forged = rec;
    forged.requestHash = shape.contentHash;
    forged.contentHash = shape.contentHash;
    std::vector<uint8_t> fb;
    poyopc::rt::SerializeRecord(forged, fb);
    raw->Put(kF, forged.requestHash, std::move(fb));
    raw->Flush();
    b.reset();
    b = NativeMachine(dir.path());
    b->Write32(kF, LiR3(3));
    b->Write32(kF + 4, interp_test::kBlr);
    CHECK_EQ(CallR3(*b->engine, kF, 0), 3u);
    const CompileStats cb = b->engine->GetCompileStats();
    CHECK_EQ(cb.diskLoaded, 0u);
    CHECK(cb.diskRejected >= 1);
    CHECK_EQ(cb.compiled, 1u);
}

TEST(RuntimeCache_LoadedRegionsInvalidate) {
    // main: r31 = F(); store `li r3, 9` over F's first word (guest store into a loaded region's code page); r3 = F()
    // + r31. F starts as `li r3, 5`.
    TempDir dir;
    const auto program = [] {
        Asm a(kOrg);
        a.stwu(r1, -16, r1);
        a.mflr(r0);
        a.stw(r0, 20, r1);
        a.stw(r31, 12, r1);
        a.blTo(kF);
        a.mr(r31, r3);
        a.LoadImm(r4, LiR3(9));
        a.LoadImm(r5, kF);
        a.stw(r4, 0, r5);
        a.blTo(kF);
        a.add(r3, r3, r31);
        a.lwz(r31, 12, r1);
        a.lwz(r0, 20, r1);
        a.mtlr(r0);
        a.addi(r1, r1, 16);
        a.blr();
        a.Finish();
        return a;
    }();
    for (int round = 0; round < 3; ++round) {
        auto m = NativeMachine(dir.path());
        if (!m) return;
        m->Load(program);
        for (int rep = 0; rep < 2; ++rep) {
            m->Write32(kF, LiR3(5));
            m->Write32(kF + 4, interp_test::kBlr);
            CHECK_EQ(CallR3(*m->engine, kOrg, 0), 14u);
        }
        // Host write over a loaded region.
        m->Write32(kF, LiR3(40));
        CHECK_EQ(CallR3(*m->engine, kF, 0), 40u);
        const CompileStats s = m->engine->GetCompileStats();
        if (round > 0) {
            CHECK(s.diskLoaded >= 3);  // main, F (5), F (9) / F (40) from the earlier rounds
            CHECK_EQ(s.compiled, 0u);
        }
        CHECK(poyo_test::CurrentFailed() == false);
        m->engine->FlushDiskCache();
    }
}

TEST(RuntimeCache_CorruptFiles) {
    for (int kind = 0; kind < 9; ++kind) {
        TempDir dir;
        const uint64_t regions = Populate(dir.path());
        if (regions == 0) return;
        std::string pack, index;
        {
            auto probe = NativeMachine(dir.path());
            pack = PackPath(*probe->engine);
            index = IndexPath(*probe->engine);
        }
        std::vector<uint8_t> p = ReadAll(pack), x = ReadAll(index);
        REQUIRE(p.size() > 64);
        switch (kind) {
            case 0: p[p.size() / 2] ^= 0x5A; break;                  // a byte inside some record
            case 1: p.resize(p.size() - 9); break;                   // partial last record
            case 2: for (auto& b : x) b = 0xEE; break;               // garbage index
            case 3: p[3] ^= 1; break;                                // bad pack header
            case 4: p.clear(); x.clear(); break;                     // empty files
            case 5: for (int i = 0; i < 100; ++i) p.push_back(static_cast<uint8_t>(i * 37)); break;  // garbage tail
            case 6: x.resize(x.size() / 2); break;                   // truncated index
            case 7: p.resize(40); break;                             // header + a fragment
            case 8: std::filesystem::remove(index); x.clear(); break;  // index gone
        }
        WriteAll(pack, p);
        if (kind != 8) WriteAll(index, x);
        for (int pass = 0; pass < 2; ++pass) {
            auto m = NativeMachine(dir.path());
            LoadSum(*m);
            CHECK_MSG(CallR3(*m->engine, kOrg, 20) == SumExpected(20, 7), "corruption %d pass %d", kind, pass);
            const CompileStats s = m->engine->GetCompileStats();
            CHECK_EQ(s.compiled + s.diskLoaded, regions);
            if (pass == 1) CHECK_MSG(s.diskLoaded == regions, "corruption %d: %llu of %llu loaded after repair", kind,
                                     static_cast<unsigned long long>(s.diskLoaded),
                                     static_cast<unsigned long long>(regions));
            m->engine->FlushDiskCache();
        }
    }
}

TEST(RuntimeCache_RandomFiles) {
    // Random bytes behind valid headers: the loader must stay in bounds and the engine correct.
    std::mt19937_64 rng(poyo_test::Seed());
    for (int iter = 0; iter < 40; ++iter) {
        TempDir dir;
        if (Populate(dir.path()) == 0) return;
        std::string pack, index;
        {
            auto probe = NativeMachine(dir.path());
            pack = PackPath(*probe->engine);
            index = IndexPath(*probe->engine);
        }
        std::vector<uint8_t> p = ReadAll(pack), x = ReadAll(index);
        const int flips = 1 + static_cast<int>(rng() % 16);
        for (int i = 0; i < flips; ++i) {
            if (!p.empty() && (rng() & 1)) p[rng() % p.size()] = static_cast<uint8_t>(rng());
            if (!x.empty() && (rng() & 3) == 0) x[rng() % x.size()] = static_cast<uint8_t>(rng());
        }
        if (rng() % 4 == 0 && p.size() > 32) p.resize(32 + rng() % (p.size() - 32));
        WriteAll(pack, p);
        WriteAll(index, x);
        auto m = NativeMachine(dir.path());
        LoadSum(*m);
        CHECK_MSG(CallR3(*m->engine, kOrg, 33) == SumExpected(33, 7), "iteration %d", iter);
        CHECK_EQ(CallR3(*m->engine, kOrg + 0x400, 4), 4u * 3 + 7);
    }
}

TEST(RuntimeCache_RecordFuzz) {
    // Real record bodies, mutated: ParseRecord stays in bounds; whatever parses is placed (never run) without
    // touching memory outside the arena.
    TempDir dir;
    if (Populate(dir.path()) == 0) return;
    auto m = NativeMachine(dir.path());
    auto raw = OpenRaw(*m->engine);
    REQUIRE(raw != nullptr);
    std::vector<std::vector<uint8_t>> bodies;
    for (uint32_t pc : {kOrg, kOrg + 0x400}) {
        std::vector<poyopc::rt::DiskCache::Entry> cands;
        raw->Candidates(pc, cands);
        for (const auto& e : cands) {
            std::vector<uint8_t> b;
            if (raw->ReadBody(e, b)) bodies.push_back(b);
        }
    }
    REQUIRE(bodies.size() == 2);
    std::string error;
    auto exec = poyopc::ExecMemory::Create(1 << 20, 1 << 16, &error);
    REQUIRE(exec != nullptr);
    poyopc::rt::Placement at;
    at.exec = exec.get();
    at.stubs.end = exec->AllocCode(4096) + 4096;
    at.stubs.constData = exec->AllocData(1024);
    at.stubs.dataEnd = at.stubs.constData + 1024;
    at.validity = exec->AllocData(1, 1);
    at.promoteCounter = exec->AllocData(4, 4);
    const uint32_t dummyLinkSlot = exec->AllocData(8, 8);
    at.linkSlot = [](void* u, uint32_t) noexcept -> uint32_t { return *static_cast<const uint32_t*>(u); };
    at.linkSlotUser = const_cast<uint32_t*>(&dummyLinkSlot);
    // The unmutated bodies parse and place.
    for (const auto& b : bodies) {
        poyopc::rt::RegionRecord r;
        REQUIRE(poyopc::rt::ParseRecord(b.data(), b.size(), r));
        uint32_t off = 0;
        bool full = false;
        CHECK(poyopc::rt::Place(r.native, at, &off, &full));
        std::vector<uint8_t> again;
        poyopc::rt::SerializeRecord(r, again);
        CHECK(again == b);
    }
    std::mt19937_64 rng(poyo_test::Seed() ^ 0xF022);
    const uint64_t iterations = EnvU64("POYO_CACHE_FUZZ", 20000);
    uint64_t parsed = 0;
    for (uint64_t i = 0; i < iterations; ++i) {
        std::vector<uint8_t> b = bodies[rng() % bodies.size()];
        switch (rng() % 4) {
            case 0:
                for (int k = 1 + static_cast<int>(rng() % 6); k > 0; --k) b[rng() % b.size()] = static_cast<uint8_t>(rng());
                break;
            case 1: b.resize(rng() % b.size()); break;
            case 2:
                for (int k = 1 + static_cast<int>(rng() % 32); k > 0; --k) b.push_back(static_cast<uint8_t>(rng()));
                break;
            case 3:  // a count field (bytes 36..55) set to something large
                if (b.size() > 56) {
                    const uint32_t v = static_cast<uint32_t>(rng());
                    std::memcpy(&b[36 + 4 * (rng() % 5)], &v, 4);
                }
                break;
        }
        poyopc::rt::RegionRecord r;
        if (!poyopc::rt::ParseRecord(b.data(), b.size(), r)) continue;
        ++parsed;
        if (exec->codeUsed() > (1u << 19)) exec->Reset(at.stubs.end);
        uint32_t off = 0;
        bool full = false;
        poyopc::rt::Place(r.native, at, &off, &full);
    }
    std::fprintf(stderr, "  record fuzz: %llu mutations, %llu still parsed\n", static_cast<unsigned long long>(iterations),
                 static_cast<unsigned long long>(parsed));
    // Random bodies.
    for (int i = 0; i < 2000; ++i) {
        std::vector<uint8_t> b(rng() % 512);
        for (auto& x : b) x = static_cast<uint8_t>(rng());
        poyopc::rt::RegionRecord r;
        poyopc::rt::ParseRecord(b.data(), b.size(), r);
    }
}

TEST(RuntimeCache_Precompile) {
    for (Mode mode : {Mode::Native, Mode::Ir}) {
        TempDir dir;
        EngineOptions o = CacheOptions(dir.path(), 2);
        auto m = Machine::Create(mode, o);
        LoadSum(*m);
        const uint32_t pcs[] = {kOrg, kOrg + 0x400};
        m->engine->Precompile(pcs, 2);
        m->engine->WaitForPrecompile();
        const CompileStats s0 = m->engine->GetCompileStats();
        CHECK_EQ(s0.precompiled, 2u);
        const auto before = m->stats();
        CHECK_EQ(CallR3(*m->engine, kOrg, 30), SumExpected(30, 7));
        const auto after = m->stats();
        // Everything the call reached was precompiled.
        CHECK_EQ(after.nativeRegions, before.nativeRegions);
        CHECK_EQ(after.irRegions, before.irRegions);
        // Again: already present.
        m->engine->Precompile(pcs, 2);
        m->engine->WaitForPrecompile();
        CHECK_EQ(m->engine->GetCompileStats().precompileSkipped, 2u);
        if (!m->native) continue;
        m->engine->FlushDiskCache();
        CHECK_EQ(m->engine->GetCompileStats().diskStored, 2u);
        // A second engine precompiles from the disk cache.
        auto n = Machine::Create(mode, o);
        LoadSum(*n);
        n->engine->Precompile(pcs, 2);
        n->engine->WaitForPrecompile();
        const CompileStats sn = n->engine->GetCompileStats();
        CHECK_EQ(sn.diskLoaded, 2u);
        CHECK_EQ(sn.compiled, 0u);
        CHECK_EQ(CallR3(*n->engine, kOrg, 30), SumExpected(30, 7));
        CHECK_EQ(n->engine->GetCompileStats().compiled, 0u);
    }
}

TEST(RuntimeCache_PrecompileThenModify) {
    // Host writes racing with Precompile: whatever order they land in, the final code is the written one.
    for (Mode mode : {Mode::Native, Mode::Ir}) {
        auto m = Machine::Create(mode, CacheOptions("", 2));
        for (int i = 0; i < 60; ++i) {
            m->Write32(kF, LiR3(i));
            m->Write32(kF + 4, interp_test::kBlr);
            const uint32_t pc = kF;
            m->engine->Precompile(&pc, 1);
            if (i & 1) m->engine->WaitForPrecompile();
            const uint32_t be = poyopc::Bswap32(LiR3(1000 + i));
            m->engine->Write(kF, &be, 4);  // races with the worker: under the engine lock
            if (!(i & 1)) m->engine->WaitForPrecompile();
            CHECK_EQ(CallR3(*m->engine, kF, 0), static_cast<uint32_t>(1000 + i));
        }
    }
}

TEST(RuntimeCache_UnalignedAndHookedPcsSkipped) {
    auto m = Machine::Create(Mode::Native, CacheOptions("", 1));
    m->Write32(kF, LiR3(3));
    m->Write32(kF + 4, interp_test::kBlr);
    m->engine->SetHook(kF, [](State& s, void*) noexcept {
        s.gpr[3] = 77;
        return poyopc::HookResult::Return;
    }, nullptr);
    const uint32_t pcs[] = {kF, kF + 2};
    m->engine->Precompile(pcs, 2);
    m->engine->WaitForPrecompile();
    CHECK_EQ(m->engine->GetCompileStats().precompiled, 0u);
    CHECK_EQ(CallR3(*m->engine, kF, 0), 77u);
}

TEST(RuntimeCache_RejectsBadLinkSlotAndWrappedIndexOffset) {
    // 1. ParseRecord must reject PClass::LinkSlot relocations with FlatMap sentinels, unaligned, or non-canonical pcs.
    for (uint32_t badTarget : {0xFFFFFFFFu, 0xFFFFFFFEu, 0x40000000u, 0x00000002u, 0x02000000u}) {
        poyopc::rt::RegionRecord rec;
        rec.entryPc = kF;
        rec.requestHash = 1;
        rec.contentHash = 2;
        rec.code = {{kF, kF + 4}};
        rec.words = {interp_test::kBlr};
        rec.native.bytes = {0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90};
        poyopc::rt::PortableReloc pr;
        pr.offset = 0;
#if defined(POYO_HOST_X64)
        pr.kind = poyopc::rt::PKind::X64Rel32;
        pr.next = 4;
#else
        pr.kind = poyopc::rt::PKind::A64B26;
        pr.next = 0;
#endif
        pr.cls = poyopc::rt::PClass::LinkSlot;
        pr.target = badTarget;
        rec.native.relocs = {pr};
        std::vector<uint8_t> raw;
        poyopc::rt::SerializeRecord(rec, raw);
        poyopc::rt::RegionRecord parsed;
        CHECK(!poyopc::rt::ParseRecord(raw.data(), raw.size(), parsed));
    }

    // 2. DiskCache::LoadIndexFile must reject index entries whose offset + FrameSpan(size) wraps uint64_t.
    TempDir dir;
    constexpr uint64_t kFp = 0x123456789ABCDEF0ull;
    auto c = poyopc::rt::DiskCache::Open(dir.path(), "wrap", kFp, nullptr);
    REQUIRE(c);
    poyopc::rt::RegionRecord rec;
    rec.entryPc = kF;
    rec.requestHash = 0x42;
    rec.contentHash = 0x43;
    rec.code = {{kF, kF + 4}};
    rec.words = {interp_test::kBlr};
    rec.native.bytes = {0x90, 0x90, 0x90, 0x90};
    std::vector<uint8_t> body;
    poyopc::rt::SerializeRecord(rec, body);
    c->Put(kF, rec.requestHash, std::move(body));
    c->Flush();
    const std::string idxPath = c->path() + "/index";
    c.reset();

    // Corrupt the index file's single entry offset to UINT64_MAX - 8 (which wraps offset + FrameSpan to < end) and
    // recompute the index header checksum so only the overflow-safe bounds check catches it.
    std::vector<uint8_t> idx;
    {
        std::ifstream in(idxPath, std::ios::binary);
        idx.assign(std::istreambuf_iterator<char>(in), {});
    }
    REQUIRE(idx.size() == 40 + 24);
    const uint64_t badOff = ~uint64_t{0} - 8u;
    for (int i = 0; i < 8; ++i) idx[40 + 16 + i] = static_cast<uint8_t>(badOff >> (8 * i));
    uint64_t packEnd = 0;
    for (int i = 0; i < 8; ++i) packEnd |= uint64_t{idx[16 + i]} << (8 * i);
    const uint64_t newHash = poyopc::Hash64(idx.data() + 40, idx.size() - 40, kFp ^ packEnd);
    for (int i = 0; i < 8; ++i) idx[32 + i] = static_cast<uint8_t>(newHash >> (8 * i));
    {
        std::ofstream out(idxPath, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(idx.data()), static_cast<std::streamsize>(idx.size()));
    }
    auto c2 = poyopc::rt::DiskCache::Open(dir.path(), "wrap", kFp, nullptr);
    REQUIRE(c2);
    // Index was rejected and Open fell back to scanning the valid pack frame!
    CHECK(c2->HasPc(kF));
    std::vector<poyopc::rt::DiskCache::Entry> cands;
    c2->Candidates(kF, cands);
    REQUIRE(cands.size() == 1);
    CHECK(cands[0].offset != badOff);
}
