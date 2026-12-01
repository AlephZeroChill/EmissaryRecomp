// SPDX-License-Identifier: GPL-2.0-or-later
//
// poyo_bench: same-code benchmark of PoyoPC (native engine, IR-interpreter engine, reference interpreter) against
// Brawl Online's Dolphin Jit64 (`dolphin_oracle bench` on the same case file).
//
//   poyo_bench list  --dol main.dol --map MAP_full.txt
//   poyo_bench gen   --dol main.dol --map MAP_full.txt --out FILE.cases [--target-insns N] [--only a,b,...]
//       builds one case per workload (driver loop + DOL image + data), calibrating the loop count with the
//       reference interpreter so one run executes about N guest instructions (default 4,000,000)
//   poyo_bench run   --cases FILE.cases [--modes native,ir,interp] [--repeat K] [--repeat-slow K2]
//                    [--dolphin PREFIX] [--out-dir DIR] [--only a,b,...] [--timeout-s S] [--quiet]
//                    [--dump-regions DIR]
//       times every case in every mode (cold = first run after a code flush, includes compilation; warm = K more
//       runs with the same memory and compiled code), checks that all runs of a mode agree, diffs the modes against
//       the reference interpreter and against Dolphin (PREFIX.jit64.results / PREFIX.jit64.bench.csv), prints a
//       table and writes DIR/bench.csv, DIR/bench.json and DIR/<mode>.results. --dump-regions: see
//       EngineMode::DumpRegions and perf_regions.py.
//
// The case file holds main.dol's bytes: keep it under build/ (never in the repository).

#include "bench_common.h"
#include "workloads.h"

#include "interp/interp.h"
#include "isa/fpenv.h"
#include "mem/guest_memory.h"
#include "oracle_protocol.h"
#include "poyopc/engine.h"
#include "poyopc/state.h"
#include "runtime/introspect.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cinttypes>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <sys/utsname.h>
#include <unistd.h>

using namespace oracle;

namespace {

uint64_t NowNs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

std::vector<std::string> Split(const std::string& s, char sep) {
    std::vector<std::string> out;
    size_t p = 0;
    while (p <= s.size()) {
        const size_t e = s.find(sep, p);
        const std::string part = s.substr(p, e == std::string::npos ? std::string::npos : e - p);
        if (!part.empty()) out.push_back(part);
        if (e == std::string::npos) break;
        p = e + 1;
    }
    return out;
}

// ---- one execution mode -----------------------------------------------------------------------------------------

struct RunOut {
    Status status = Status::Skipped;
    uint64_t ns = 0;
    uint64_t instructions = 0;  // interpreter only
    Result result;
};

class Mode {
public:
    virtual ~Mode() = default;
    virtual const char* Name() const = 0;
    // Loads the case's memory and drops compiled code (the next Run is cold).
    virtual void Setup(const Case& c) = 0;
    // One timed run. `reapply`: restore the case's memory first (warm re-runs).
    virtual RunOut Run(const Case& c, bool reapply) = 0;
    virtual void Teardown(const Case&) {}
    virtual std::string Stats() const { return ""; }
};

void FillResult(const Case& c, const poyopc::State& s, const poyopc::GuestMemory& m, Status st, Result& r) {
    r.id = c.id;
    r.status = st;
    bench::SaveRegState(s, r.state);
    bench::CaseMemory::ReadRanges(m, c, r);
}

class InterpMode final : public Mode {
public:
    InterpMode() {
        std::string err;
        mem_ = poyopc::GuestMemory::Create(&err);
        if (!mem_) {
            std::fprintf(stderr, "GuestMemory: %s\n", err.c_str());
            std::exit(1);
        }
        bus_ = mem_->MakeBus();
        state_ = std::make_unique<poyopc::State>();
    }
    const char* Name() const override { return "interp"; }
    void Setup(const Case& c) override { cm_.Prepare(*mem_, c, 0); }
    RunOut Run(const Case& c, bool reapply) override {
        if (reapply) bench::CaseMemory::Reapply(*mem_, c);
        poyopc::State& s = *state_;
        bench::LoadRegState(s, c.init, c.start);
        const uint32_t end = c.EndPc();
        uint64_t n = 0;
        RunOut o;
        poyopc::ir::ExitReason why;
        {
            poyopc::isa::FpEnvScope env(s.fpscr);
            const uint64_t t0 = NowNs();
            why = poyopc::interp::Run(s, bus_, end, maxInstructions, &n);
            o.ns = NowNs() - t0;
        }
        o.instructions = n;
        o.status = why != poyopc::ir::ExitReason::None ? Status::Exception : s.pc == end ? Status::Ok : Status::Timeout;
        FillResult(c, s, *mem_, o.status, o.result);
        o.result.instructions = static_cast<uint32_t>(std::min<uint64_t>(n, 0xFFFFFFFFu));
        return o;
    }
    uint64_t maxInstructions = 4000000000ull;

private:
    std::unique_ptr<poyopc::GuestMemory> mem_;
    poyopc::Bus bus_;
    bench::CaseMemory cm_;
    std::unique_ptr<poyopc::State> state_;
};

poyopc::HookResult StopHook(poyopc::State&, void*) noexcept { return poyopc::HookResult::Exit; }

// Asks the engine to stop when one run exceeds the timeout.
class Watchdog {
public:
    Watchdog(poyopc::Engine* e, double seconds) : engine_(e), limitNs_(static_cast<uint64_t>(seconds * 1e9)) {
        thread_ = std::thread([this] { Loop(); });
    }
    ~Watchdog() {
        {
            std::lock_guard<std::mutex> l(m_);
            quit_ = true;
        }
        cv_.notify_all();
        thread_.join();
    }
    void Arm() {
        std::lock_guard<std::mutex> l(m_);
        armedAt_ = NowNs();
        fired_ = false;
    }
    bool Disarm() {
        std::lock_guard<std::mutex> l(m_);
        armedAt_ = 0;
        return fired_;
    }

private:
    void Loop() {
        std::unique_lock<std::mutex> l(m_);
        while (!quit_) {
            cv_.wait_for(l, std::chrono::milliseconds(50));
            if (armedAt_ != 0 && !fired_ && NowNs() - armedAt_ > limitNs_) {
                fired_ = true;
                engine_->RequestStop();
            }
        }
    }
    poyopc::Engine* engine_;
    uint64_t limitNs_;
    std::mutex m_;
    std::condition_variable cv_;
    bool quit_ = false, fired_ = false;
    uint64_t armedAt_ = 0;
    std::thread thread_;
};

class EngineMode final : public Mode {
public:
    EngineMode(bool jit, double timeoutS) : jit_(jit) {
        poyopc::EngineOptions o;
        o.jit = jit;
        std::string err;
        engine_ = poyopc::Engine::Create(o, &err);
        if (!engine_) {
            std::fprintf(stderr, "Engine::Create: %s\n", err.c_str());
            std::exit(1);
        }
        state_ = std::make_unique<poyopc::State>();
        native_ = poyopc::rt::GetEngineStats(*engine_).native;
        dog_ = std::make_unique<Watchdog>(engine_.get(), timeoutS);
    }
    const char* Name() const override { return jit_ ? "native" : "ir"; }
    bool native() const { return native_; }
    void Setup(const Case& c) override {
        cm_.Prepare(engine_->memory(), c, 0);
        engine_->Flush();
        engine_->SetHook(c.EndPc(), &StopHook, nullptr);
        before_ = poyopc::rt::GetEngineStats(*engine_);
    }
    RunOut Run(const Case& c, bool reapply) override {
        if (reapply) bench::CaseMemory::Reapply(engine_->memory(), c);
        poyopc::State& s = *state_;
        bench::LoadRegState(s, c.init, c.start);
        RunOut o;
        dog_->Arm();
        const uint64_t t0 = NowNs();
        const poyopc::RunResult r = engine_->Run(s, c.start);
        o.ns = NowNs() - t0;
        const bool fired = dog_->Disarm();
        if (r.kind == poyopc::ExitKind::HookExit && s.pc == c.EndPc()) o.status = Status::Ok;
        else if (r.kind == poyopc::ExitKind::Stopped || fired) o.status = Status::Timeout;
        else o.status = Status::Exception;
        FillResult(c, s, engine_->memory(), o.status, o.result);
        return o;
    }
    void Teardown(const Case& c) override {
        after_ = poyopc::rt::GetEngineStats(*engine_);
        engine_->ClearHook(c.EndPc());
    }
    // Writes DIR/<case>.regions.txt (code offset, size, guest entry pc of every published region whose entry lies in
    // the case's code window or MemInit ranges, found through the dispatch table) and DIR/<case>.code.bin (the code
    // arena bytes up to the last region's end, offset 0 = arena start): perf reports compiled code as offsets into the
    // "memfd:poyopc" mapping, which tools/bench/perf_regions.py maps back to guest pcs; objdump the .bin for code.
    void DumpRegions(const Case& c, const std::string& dir) const {
        poyopc::GuestMemory& m = engine_->memory();
        std::vector<std::pair<uint32_t, uint32_t>> regions;  // offset, pc
        std::set<uint32_t> seen;
        const auto scan = [&](uint32_t a, uint32_t n) {
            for (uint32_t pc = a & ~3u; pc < a + n; pc += 4) {
                const uint32_t off = __atomic_load_n(m.DispatchEntry(pc), __ATOMIC_ACQUIRE);
                if (off != 0 && seen.insert(off).second) regions.push_back({off, pc});
            }
        };
        scan(c.start, oracle::kMaxCodeWords * 4 + 4);
        for (const MemInit& mi : c.memInit) scan(mi.address, static_cast<uint32_t>(mi.bytes.size()));
        std::sort(regions.begin(), regions.end());
        // The RX view of the code arena: the executable "memfd:poyopc" mapping.
        uintptr_t base = 0;
        uint64_t pgoff = 0;
        if (std::FILE* f = std::fopen("/proc/self/maps", "r")) {
            char line[512];
            while (std::fgets(line, sizeof line, f)) {
                unsigned long lo = 0, hi = 0, off = 0;
                char perms[8] = {};
                if (std::sscanf(line, "%lx-%lx %7s %lx", &lo, &hi, perms, &off) == 4 && perms[2] == 'x' &&
                    std::strstr(line, "memfd:poyopc")) {
                    base = lo - off;  // arena offset 0
                    pgoff = off;
                    break;
                }
            }
            std::fclose(f);
        }
        std::string txt = "# offset size guest_pc (code arena offsets; arena RX base " +
                          std::to_string(static_cast<unsigned long long>(base)) + ")\n";
        for (size_t i = 0; i < regions.size(); ++i) {
            const uint32_t size = i + 1 < regions.size() ? regions[i + 1].first - regions[i].first : 0;
            char line[96];
            std::snprintf(line, sizeof line, "%08x %8u %08x\n", regions[i].first, size, regions[i].second);
            txt += line;
        }
        WriteFile((dir + "/" + c.name + ".regions.txt").c_str(), std::vector<uint8_t>(txt.begin(), txt.end()));
        if (base != 0 && !regions.empty()) {
            const uint32_t end = regions.back().first + 0x10000;  // the last region: up to 64 KiB (bounded below)
            std::vector<uint8_t> code;
            // Read through /proc/self/mem so a short mapping end cannot fault.
            if (std::FILE* f = std::fopen("/proc/self/mem", "rb")) {
                code.resize(end);
                if (std::fseek(f, static_cast<long>(base), SEEK_SET) == 0) code.resize(std::fread(code.data(), 1, end, f));
                else code.clear();
                std::fclose(f);
            }
            (void)pgoff;
            WriteFile((dir + "/" + c.name + ".code.bin").c_str(), code);
        }
    }

    std::string Stats() const override {
        char buf[200];
        std::snprintf(buf, sizeof buf, "nativeRegions=%" PRIu64 " irRegions=%" PRIu64 " irFallbacks=%" PRIu64
                      " shrinks=%" PRIu64 " invalidated=%" PRIu64,
                      after_.nativeRegions - before_.nativeRegions, after_.irRegions - before_.irRegions,
                      after_.irFallbacks - before_.irFallbacks, after_.shrinks - before_.shrinks,
                      after_.invalidated - before_.invalidated);
        return buf;
    }

private:
    bool jit_;
    bool native_ = false;
    std::unique_ptr<poyopc::Engine> engine_;
    std::unique_ptr<poyopc::State> state_;
    bench::CaseMemory cm_;
    std::unique_ptr<Watchdog> dog_;
    poyopc::rt::EngineStats before_, after_;
};

// ---- statistics / comparison --------------------------------------------------------------------------------------

struct Timing {
    uint64_t cold = 0;
    std::vector<uint64_t> warm;
    double Median() const {
        if (warm.empty()) return static_cast<double>(cold);
        std::vector<uint64_t> w = warm;
        std::sort(w.begin(), w.end());
        const size_t n = w.size();
        return n % 2 ? static_cast<double>(w[n / 2]) : 0.5 * static_cast<double>(w[n / 2 - 1] + w[n / 2]);
    }
    uint64_t Min() const { return warm.empty() ? cold : *std::min_element(warm.begin(), warm.end()); }
    uint64_t Max() const { return warm.empty() ? cold : *std::max_element(warm.begin(), warm.end()); }
    // (max - min) / median, percent
    double SpreadPct() const {
        const double m = Median();
        return m > 0 ? 100.0 * static_cast<double>(Max() - Min()) / m : 0;
    }
};

constexpr uint32_t kFpscrStatus = 0xFFFFF700u;  // bits Jit64 leaves alone under P+ settings

// Differences between two results. loose: NaN payloads equal, FPSCR status bits ignored.
std::vector<std::string> Diff(const Result& a, const Result& b, bool loose) {
    Result x = a, y = b;
    if (loose) {
        x.state.fpscr &= ~kFpscrStatus;
        y.state.fpscr &= ~kFpscrStatus;
    }
    return DiffResults(x, y, loose);
}

struct ModeResult {
    bool present = false;
    Status status = Status::Skipped;
    Timing t;
    Result result;
    bool consistent = true;  // every run gave the same final state / memory
    std::string stats;
};

struct CaseReport {
    const Case* c = nullptr;
    uint64_t instructions = 0;  // reference interpreter
    std::map<std::string, ModeResult> modes;  // interp, ir, native, dolphin
};

bool ReadDolphinBench(const std::string& prefix, std::map<uint32_t, ModeResult>& out, std::string* err) {
    std::vector<uint8_t> file;
    std::vector<Result> results;
    const std::string rpath = prefix + ".jit64.results";
    if (!ReadFile(rpath.c_str(), file) || !ParseResults(file, results)) {
        *err = "cannot read " + rpath;
        return false;
    }
    std::map<uint32_t, Result> byId;
    for (Result& r : results) byId[r.id] = std::move(r);
    const std::string cpath = prefix + ".jit64.bench.csv";
    std::FILE* f = std::fopen(cpath.c_str(), "r");
    if (!f) {
        *err = "cannot read " + cpath;
        return false;
    }
    char line[1 << 16];
    bool header = true;
    while (std::fgets(line, sizeof line, f)) {
        if (header) {
            header = false;
            continue;
        }
        // id,name,status,consistent,cold_ns,warm_ns(;-separated)
        const std::vector<std::string> cols = Split(std::string(line, std::strcspn(line, "\r\n")), ',');
        if (cols.size() < 5) continue;
        ModeResult m;
        m.present = true;
        const uint32_t id = static_cast<uint32_t>(std::strtoul(cols[0].c_str(), nullptr, 10));
        m.consistent = cols[3] == "1";
        m.t.cold = std::strtoull(cols[4].c_str(), nullptr, 10);
        if (cols.size() > 5)
            for (const std::string& w : Split(cols[5], ';')) m.t.warm.push_back(std::strtoull(w.c_str(), nullptr, 10));
        auto it = byId.find(id);
        if (it != byId.end()) {
            m.result = it->second;
            m.status = it->second.status;
        }
        out[id] = std::move(m);
    }
    std::fclose(f);
    return true;
}

std::string JsonEscape(const std::string& s) {
    std::string o;
    for (char ch : s) {
        if (ch == '"' || ch == '\\') o += '\\';
        if (static_cast<unsigned char>(ch) < 0x20) continue;
        o += ch;
    }
    return o;
}

std::string HostSummary() {
    std::string cpu = "?";
    if (std::FILE* f = std::fopen("/proc/cpuinfo", "r")) {
        char line[512];
        while (std::fgets(line, sizeof line, f)) {
            if (std::strncmp(line, "model name", 10) == 0) {
                const char* p = std::strchr(line, ':');
                if (p) cpu = std::string(p + 2, std::strcspn(p + 2, "\n"));
                break;
            }
        }
        std::fclose(f);
    }
    double load[3] = {0, 0, 0};
    if (getloadavg(load, 3) < 0) load[0] = -1;
    char buf[512];
    std::snprintf(buf, sizeof buf, "%s; load average %.2f %.2f %.2f", cpu.c_str(), load[0], load[1], load[2]);
    return buf;
}

// ---- commands -------------------------------------------------------------------------------------------------------

int Usage() {
    std::fprintf(stderr,
                 "usage:\n"
                 "  poyo_bench list --dol main.dol --map MAP_full.txt\n"
                 "  poyo_bench gen  --dol main.dol --map MAP_full.txt --out FILE.cases [--target-insns N] [--only a,b]\n"
                 "  poyo_bench run  --cases FILE.cases [--modes native,ir,interp] [--repeat K] [--repeat-slow K2]\n"
                 "                  [--dolphin PREFIX] [--out-dir DIR] [--only a,b] [--timeout-s S] [--quiet]\n"
                 "                  [--dump-regions DIR]   (native: region map + code bytes per case, for perf)\n");
    return 2;
}

int CmdGen(const bench::DolImage& dol, const std::string& outPath, uint64_t target, const std::set<std::string>& only) {
    const auto list = bench::ListWorkloads(dol);
    InterpMode interp;
    std::vector<Case> cases;
    std::printf("%-22s %-10s %12s %10s %12s  %s\n", "workload", "kind", "insns/iter", "iters", "insns/run", "target");
    for (size_t i = 0; i < list.size(); ++i) {
        if (!only.empty() && !only.count(list[i].name)) continue;
        std::string err;
        Case c;
        uint64_t counts[2] = {0, 0};
        bool ok = true;
        for (int k = 0; k < 2 && ok; ++k) {
            const uint32_t iters = k == 0 ? 1 : 3;
            if (!bench::BuildWorkloadCase(dol, i, iters, static_cast<uint32_t>(i), c, &err)) {
                std::printf("%-22s skipped: %s\n", list[i].name.c_str(), err.c_str());
                ok = false;
                break;
            }
            interp.maxInstructions = 200000000ull;
            interp.Setup(c);
            const RunOut o = interp.Run(c, false);
            if (o.status != Status::Ok) {
                std::printf("%-22s skipped: status %s at pc %08x after %" PRIu64 " instructions\n",
                            list[i].name.c_str(), StatusName(o.status), o.result.state.pc, o.instructions);
                ok = false;
            }
            counts[k] = o.instructions;
        }
        if (!ok) continue;
        const uint64_t perIter = std::max<uint64_t>(1, (counts[1] - counts[0]) / 2);
        const uint64_t iters = std::clamp<uint64_t>(target / perIter, 1, 0x7FFF0000u);
        bench::BuildWorkloadCase(dol, i, static_cast<uint32_t>(iters), static_cast<uint32_t>(i), c, &err);
        interp.maxInstructions = 4000000000ull;
        interp.Setup(c);
        const RunOut o = interp.Run(c, false);
        if (o.status != Status::Ok) {
            std::printf("%-22s skipped: final status %s\n", list[i].name.c_str(), StatusName(o.status));
            continue;
        }
        // Dolphin's budget is cycle based (oracle_dolphin.cpp: 8 cycles per instruction + 10000): generous.
        c.maxInstructions = static_cast<uint32_t>(std::min<uint64_t>(0xFFFFFFF0ull / 8, o.instructions * 2 + 1000000));
        const std::vector<uint8_t> expect = bench::ExpectedOut(i);
        if (!expect.empty()) {
            const MemDump& out = o.result.mem[0];
            const bool same = out.bytes.size() >= expect.size() &&
                              std::memcmp(out.bytes.data(), expect.data(), expect.size()) == 0;
            std::printf("%-22s   output check: %s\n", list[i].name.c_str(), same ? "matches the original data" : "WRONG");
            if (!same) continue;
        }
        std::printf("%-22s %-10s %12" PRIu64 " %10" PRIu64 " %12" PRIu64 "  %s\n", list[i].name.c_str(),
                    list[i].kind.c_str(), perIter, iters, o.instructions, list[i].target.c_str());
        cases.push_back(std::move(c));
    }
    if (!WriteFile(outPath.c_str(), BuildCaseFile(cases))) {
        std::fprintf(stderr, "cannot write %s\n", outPath.c_str());
        return 1;
    }
    std::printf("%zu cases -> %s\n", cases.size(), outPath.c_str());
    return 0;
}

int CmdRun(const std::string& casesPath, const std::vector<std::string>& modeNames, int repeat, int repeatSlow,
           const std::string& dolphinPrefix, const std::string& outDir, const std::set<std::string>& only,
           double timeoutS, bool quiet, const std::string& regionDir) {
    std::vector<uint8_t> file;
    std::vector<Case> cases;
    if (!ReadFile(casesPath.c_str(), file) || !ParseCases(file, cases)) {
        std::fprintf(stderr, "cannot read cases from %s\n", casesPath.c_str());
        return 1;
    }
    file.clear();
    file.shrink_to_fit();
    if (!only.empty())
        cases.erase(std::remove_if(cases.begin(), cases.end(), [&](const Case& c) { return !only.count(c.name); }),
                    cases.end());

    std::map<uint32_t, ModeResult> dolphin;
    if (!dolphinPrefix.empty()) {
        std::string err;
        if (!ReadDolphinBench(dolphinPrefix, dolphin, &err)) {
            std::fprintf(stderr, "%s\n", err.c_str());
            return 1;
        }
    }

    std::vector<CaseReport> reports(cases.size());
    for (size_t k = 0; k < cases.size(); ++k) {
        reports[k].c = &cases[k];
        auto it = dolphin.find(cases[k].id);
        if (it != dolphin.end()) reports[k].modes["dolphin"] = it->second;
    }

    // Modes run one after another (one engine alive at a time); interp first gives the instruction counts.
    std::vector<std::string> order;
    for (const char* m : {"interp", "ir", "native"})
        if (std::find(modeNames.begin(), modeNames.end(), m) != modeNames.end()) order.push_back(m);
    bool nativeAvailable = true;
    for (const std::string& mn : order) {
        std::unique_ptr<Mode> mode;
        int reps = repeat;
        if (mn == "interp") {
            mode = std::make_unique<InterpMode>();
            reps = repeatSlow;
        } else if (mn == "ir") {
            mode = std::make_unique<EngineMode>(false, timeoutS);
            reps = repeatSlow;
        } else {
            auto e = std::make_unique<EngineMode>(true, timeoutS);
            nativeAvailable = e->native();
            if (!nativeAvailable) std::fprintf(stderr, "warning: no native backend linked: 'native' runs the IR\n");
            mode = std::move(e);
        }
        std::vector<Result> all;
        for (CaseReport& rep : reports) {
            const Case& c = *rep.c;
            ModeResult mr;
            mr.present = true;
            mode->Setup(c);
            RunOut first = mode->Run(c, false);
            mr.t.cold = first.ns;
            mr.status = first.status;
            mr.result = first.result;
            if (mn == "interp") rep.instructions = first.instructions;
            for (int r = 0; r < reps && first.status == Status::Ok; ++r) {
                RunOut w = mode->Run(c, true);
                mr.t.warm.push_back(w.ns);
                if (w.status != first.status || !Diff(w.result, first.result, false).empty()) mr.consistent = false;
            }
            if (!regionDir.empty() && mn == "native") static_cast<EngineMode*>(mode.get())->DumpRegions(c, regionDir);
            mode->Teardown(c);
            mr.stats = mode->Stats();
            if (!quiet)
                std::fprintf(stderr, "  %-7s %-22s %-9s cold %9.3f ms  warm median %9.3f ms  (%zu runs) %s\n",
                             mn.c_str(), c.name.c_str(), StatusName(mr.status), mr.t.cold / 1e6, mr.t.Median() / 1e6,
                             mr.t.warm.size(), mr.stats.c_str());
            all.push_back(mr.result);
            rep.modes[mn] = std::move(mr);
        }
        if (!outDir.empty()) {
            const std::string p = outDir + "/" + mn + ".results";
            WriteFile(p.c_str(), BuildResultFile(all, Engine::PoyoInterp));
        }
    }

    // ---- table
    const auto ms = [](double ns) { return ns / 1e6; };
    std::printf("\nPoyoPC vs Dolphin Jit64, same code (%s)\nhost: %s\n", casesPath.c_str(), HostSummary().c_str());
    std::printf("warm = median of K runs (memory restored, compiled code kept); cold = first run after a code flush\n"
                "(includes compilation). ns/i = warm ns per guest instruction (reference interpreter count).\n\n");
    std::printf("%-20s %11s | %9s %6s %5s | %9s %6s %5s | %7s | %9s %6s | %9s %6s | %9s %9s | %s\n", "workload",
                "insns", "dolphin", "ns/i", "sprd", "native", "ns/i", "sprd", "nat/dol", "ir", "ns/i", "interp", "ns/i",
                "cold dol", "cold nat", "correctness");
    std::string csv =
        "workload,instructions,dolphin_warm_ns,dolphin_min_ns,dolphin_max_ns,dolphin_cold_ns,native_warm_ns,"
        "native_min_ns,native_max_ns,native_cold_ns,ir_warm_ns,ir_cold_ns,interp_warm_ns,interp_cold_ns,"
        "native_over_dolphin,correctness\n";
    std::string json = "{\n  \"cases\": \"" + JsonEscape(casesPath) + "\",\n  \"host\": \"" +
                       JsonEscape(HostSummary()) + "\",\n  \"repeat\": " + std::to_string(repeat) +
                       ",\n  \"repeat_slow\": " + std::to_string(repeatSlow) + ",\n  \"workloads\": [\n";
    std::vector<std::string> details;
    double logSum = 0;
    int logN = 0;
    for (size_t k = 0; k < reports.size(); ++k) {
        CaseReport& rep = reports[k];
        const Case& c = *rep.c;
        const double insns = static_cast<double>(rep.instructions);
        const auto get = [&](const char* m) -> const ModeResult* {
            auto it = rep.modes.find(m);
            return it == rep.modes.end() || !it->second.present ? nullptr : &it->second;
        };
        const ModeResult* dol = get("dolphin");
        const ModeResult* nat = get("native");
        const ModeResult* irm = get("ir");
        const ModeResult* itp = get("interp");

        // Correctness: every mode against the reference interpreter (exact), Dolphin also loose.
        std::string corr;
        const auto check = [&](const char* name, const ModeResult* m, bool alsoLoose) {
            if (!m || !itp) return;
            if (!m->consistent) corr += std::string(corr.empty() ? "" : " ") + name + ":runs-differ";
            const auto d = Diff(m->result, itp->result, false);
            if (d.empty()) return;
            const auto l = alsoLoose ? Diff(m->result, itp->result, true) : d;
            char b[96];
            if (l.empty()) std::snprintf(b, sizeof b, "%s:nan/fpscr-only(%zu)", name, d.size());
            else std::snprintf(b, sizeof b, "%s:DIFF(%zu)", name, l.size());
            corr += std::string(corr.empty() ? "" : " ") + b;
            std::string det = c.name + " (" + name + " vs interp):\n";
            for (size_t i = 0; i < d.size() && i < 12; ++i) det += "    " + std::string(name) + " vs interp  " + d[i] + "\n";
            details.push_back(det);
        };
        if (itp && !itp->consistent) corr += "interp:runs-differ";
        check("ir", irm, false);
        check("native", nat, false);
        check("dolphin", dol, true);
        if (corr.empty()) corr = "all match";
        if (itp && itp->status != Status::Ok) corr = std::string("interp status ") + StatusName(itp->status);

        const auto cell = [&](const ModeResult* m, char* out, size_t n, bool withNs) {
            if (!m || m->status != Status::Ok) {
                std::snprintf(out, n, withNs ? "%9s %6s %5s" : "%9s %6s", m ? StatusName(m->status) : "-", "", "");
                return;
            }
            const double med = m->t.Median();
            if (withNs)
                std::snprintf(out, n, "%9.3f %6.2f %4.0f%%", ms(med), insns > 0 ? med / insns : 0, m->t.SpreadPct());
            else
                std::snprintf(out, n, "%9.3f %6.2f", ms(med), insns > 0 ? med / insns : 0);
        };
        char cd[64], cn[64], ci[64], cp[64];
        cell(dol, cd, sizeof cd, true);
        cell(nat, cn, sizeof cn, true);
        cell(irm, ci, sizeof ci, false);
        cell(itp, cp, sizeof cp, false);
        double ratio = 0;
        if (dol && nat && dol->status == Status::Ok && nat->status == Status::Ok && dol->t.Median() > 0) {
            ratio = nat->t.Median() / dol->t.Median();
            logSum += std::log(ratio);
            ++logN;
        }
        char rs[16] = "-";
        if (ratio > 0) std::snprintf(rs, sizeof rs, "%7.2fx", ratio);
        char cold1[16] = "-", cold2[16] = "-";
        if (dol) std::snprintf(cold1, sizeof cold1, "%9.3f", ms(static_cast<double>(dol->t.cold)));
        if (nat) std::snprintf(cold2, sizeof cold2, "%9.3f", ms(static_cast<double>(nat->t.cold)));
        std::printf("%-20s %11" PRIu64 " | %s | %s | %7s | %s | %s | %9s %9s | %s\n", c.name.c_str(), rep.instructions,
                    cd, cn, rs, ci, cp, cold1, cold2, corr.c_str());

        const auto num = [](const ModeResult* m, double v) { return m ? std::to_string(static_cast<uint64_t>(v)) : ""; };
        csv += c.name + "," + std::to_string(rep.instructions) + "," + num(dol, dol ? dol->t.Median() : 0) + "," +
               num(dol, dol ? dol->t.Min() : 0) + "," + num(dol, dol ? dol->t.Max() : 0) + "," +
               num(dol, dol ? dol->t.cold : 0) + "," + num(nat, nat ? nat->t.Median() : 0) + "," +
               num(nat, nat ? nat->t.Min() : 0) + "," + num(nat, nat ? nat->t.Max() : 0) + "," +
               num(nat, nat ? nat->t.cold : 0) + "," + num(irm, irm ? irm->t.Median() : 0) + "," +
               num(irm, irm ? irm->t.cold : 0) + "," + num(itp, itp ? itp->t.Median() : 0) + "," +
               num(itp, itp ? itp->t.cold : 0) + "," + (ratio > 0 ? std::to_string(ratio) : "") + "," + corr + "\n";
        json += "    {\"name\": \"" + JsonEscape(c.name) + "\", \"instructions\": " + std::to_string(rep.instructions) +
                ", \"correctness\": \"" + JsonEscape(corr) + "\"";
        for (const auto& [mname, m] : rep.modes) {
            if (!m.present) continue;
            json += ", \"" + mname + "\": {\"status\": \"" + StatusName(m.status) +
                    "\", \"cold_ns\": " + std::to_string(m.t.cold) + ", \"warm_median_ns\": " +
                    std::to_string(static_cast<uint64_t>(m.t.Median())) + ", \"warm_ns\": [";
            for (size_t i = 0; i < m.t.warm.size(); ++i) json += std::string(i ? "," : "") + std::to_string(m.t.warm[i]);
            json += "], \"consistent\": " + std::string(m.consistent ? "true" : "false");
            if (!m.stats.empty()) json += ", \"stats\": \"" + JsonEscape(m.stats) + "\"";
            json += "}";
        }
        json += std::string("}") + (k + 1 < reports.size() ? "," : "") + "\n";
    }
    json += "  ]\n}\n";
    if (logN > 0) std::printf("\ngeometric mean native/dolphin (warm): %.3fx over %d workloads\n", std::exp(logSum / logN), logN);
    if (!details.empty()) {
        std::printf("\ndifferences (first lines):\n");
        for (const std::string& d : details) std::printf("  %s", d.c_str());
    }
    if (!outDir.empty()) {
        WriteFile((outDir + "/bench.csv").c_str(), std::vector<uint8_t>(csv.begin(), csv.end()));
        WriteFile((outDir + "/bench.json").c_str(), std::vector<uint8_t>(json.begin(), json.end()));
        std::printf("\nwrote %s/bench.csv, %s/bench.json\n", outDir.c_str(), outDir.c_str());
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) return Usage();
    const std::string cmd = argv[1];
    std::string dolPath, mapPath, outPath, casesPath, dolphinPrefix, outDir, regionDir;
    std::vector<std::string> modes = {"interp", "ir", "native"};
    std::set<std::string> only;
    uint64_t target = 4000000;
    int repeat = 9, repeatSlow = 2;
    double timeoutS = 120;
    bool quiet = false;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> const char* { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--dol") dolPath = next();
        else if (a == "--map") mapPath = next();
        else if (a == "--out") outPath = next();
        else if (a == "--cases") casesPath = next();
        else if (a == "--dolphin") dolphinPrefix = next();
        else if (a == "--out-dir") outDir = next();
        else if (a == "--modes") modes = Split(next(), ',');
        else if (a == "--only") for (const auto& s : Split(next(), ',')) only.insert(s);
        else if (a == "--target-insns") target = std::strtoull(next(), nullptr, 0);
        else if (a == "--repeat") repeat = std::atoi(next());
        else if (a == "--repeat-slow") repeatSlow = std::atoi(next());
        else if (a == "--timeout-s") timeoutS = std::atof(next());
        else if (a == "--dump-regions") regionDir = next();
        else if (a == "--quiet") quiet = true;
        else return Usage();
    }
    if (cmd == "list" || cmd == "gen") {
        bench::DolImage dol;
        std::string err;
        if (dolPath.empty() || mapPath.empty() || !dol.Load(dolPath, mapPath, &err)) {
            std::fprintf(stderr, "%s\n", err.empty() ? "--dol and --map are required" : err.c_str());
            return 1;
        }
        if (cmd == "list") {
            std::printf("r2 %08x r13 %08x\n", dol.r2, dol.r13);
            for (const auto& w : bench::ListWorkloads(dol))
                std::printf("%-22s %-10s %s\n", w.name.c_str(), w.kind.c_str(), w.target.c_str());
            return 0;
        }
        if (outPath.empty()) return Usage();
        return CmdGen(dol, outPath, target, only);
    }
    if (cmd == "run") {
        if (casesPath.empty()) return Usage();
        return CmdRun(casesPath, modes, repeat, repeatSlow, dolphinPrefix, outDir, only, timeoutS, quiet, regionDir);
    }
    return Usage();
}
