// SPDX-License-Identifier: GPL-2.0-or-later
//
// oracle_diff: replays a dolphin_oracle case file on PoyoPC and diffs the final state against a Dolphin result file
// (Jit64 by default). Engines: the reference interpreter (src/interp, the default), or the whole engine
// (Engine::Run) compiling to host code (`native`) or running its IR interpreter (`ir`).
//
//   oracle_diff --cases FILE.cases --dolphin FILE.jit64.results [--engine interp|ir|native|all] [--out FILE]
//               [--nan-loose] [--ignore-fpscr-status] [--ignore-cr-so] [--max N] [--quiet] [--summary]
//               [--examples N] [--timeout-ms N]
//
// Interpreter: the memory / register setup mirrors oracle_dolphin.cpp (see oracle_protocol.h): the code window, the
// data windows and the previous case's ranges are zeroed, MemInits applied, code written, and `b .` placed at the end
// pc when that word is zero; interp::Run stops at the end pc.
// Engines: the same setup on the engine's GuestMemory (tools/bench/bench_common.h), the written ranges invalidated,
// and the end pc's word left zero, so compiled code leaves through an Invalid exit exactly at the end pc (status
// ok); sc / trap / rfi / an invalid word elsewhere is status exception, a run longer than --timeout-ms (watchdog
// RequestStop) is status timeout. With an engine, the interpreter also runs and the engine is diffed against it
// ("vs interp": should be zero, any difference is the engine's own bug).
// --summary (default with an engine) classifies every case that differs from Dolphin into the known residual
// categories (NaN payloads, FPSCR / CR SO bookkeeping, mffs ps1, rlwinm. wrap-mask CR0, uncached sub-word stores,
// Jit64 alerts) and lists anything else as OTHER with examples.

#include <algorithm>
#include <chrono>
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

#include "bench_common.h"
#include "interp/interp.h"
#include "isa/cr.h"
#include "isa/fpenv.h"
#include "mem/bus.h"
#include "mem/test_window.h"
#include "oracle_protocol.h"
#include "poyopc/engine.h"
#include "poyopc/state.h"
#include "runtime/introspect.h"

using namespace oracle;

namespace {

constexpr uint32_t kFpscrStatus = 0xFFFFF700u;  // bits Jit64 leaves alone under P+ settings
constexpr uint32_t kCodeWindow = kMaxCodeWords * 4;

uint64_t NowNs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

// ---- reference interpreter --------------------------------------------------------------------------------------

struct Runner {
    poyopc::TestWindow tw;
    std::vector<MemRange> dirty;

    void Zero(uint32_t a, uint32_t n) {
        if (n == 0) return;
        std::vector<uint8_t> z(n, 0);
        tw.PokeBytes(a, z.data(), n);
    }

    Result Run(const Case& c) {
        Result r;
        r.id = c.id;
        for (const MemRange& m : dirty) Zero(m.address, m.length);
        dirty.clear();
        Zero(kDataBase, kDataSize);
        Zero(kMem2DataBase, kDataSize);
        Zero(c.start, kCodeWindow + 4);
        for (const MemInit& m : c.memInit) {
            tw.PokeBytes(m.address, m.bytes.data(), static_cast<uint32_t>(m.bytes.size()));
            dirty.push_back({m.address, static_cast<uint32_t>(m.bytes.size())});
        }
        for (size_t i = 0; i < c.code.size(); ++i) tw.Poke32(c.start + 4 * static_cast<uint32_t>(i), c.code[i]);
        const uint32_t end = c.EndPc();
        if (poyopc::BusRead32(tw.bus(), end) == 0) tw.Poke32(end, 0x48000000);  // b .
        for (const MemRange& m : c.memRead) dirty.push_back(m);
        dirty.push_back({c.start, kCodeWindow + 4});
        dirty.push_back({end, 4});

        auto st = std::make_unique<poyopc::State>();
        poyopc::State& s = *st;
        bench::LoadRegState(s, c.init, c.start);

        uint64_t executed = 0;
        poyopc::isa::FpEnvScope env(s.fpscr);
        const poyopc::ir::ExitReason why = poyopc::interp::Run(s, tw.bus(), end, c.MaxInstructions(), &executed);
        r.instructions = static_cast<uint32_t>(executed);
        if (why == poyopc::ir::ExitReason::None)
            r.status = s.pc == end ? Status::Ok : Status::Timeout;
        else
            r.status = Status::Exception;  // sc / trap / invalid: Dolphin reports the vector; compare status only

        bench::SaveRegState(s, r.state);
        for (const MemRange& m : c.memRead) {
            MemDump d;
            d.address = m.address;
            d.bytes.resize(m.length);
            for (uint32_t k = 0; k < m.length; ++k) d.bytes[k] = poyopc::BusRead8(tw.bus(), m.address + k);
            r.mem.push_back(std::move(d));
        }
        return r;
    }
};

// ---- the engine (native or IR) ----------------------------------------------------------------------------------

class EngineRunner {
public:
    EngineRunner(bool jit, double timeoutMs) : limitNs_(static_cast<uint64_t>(timeoutMs * 1e6)) {
        poyopc::EngineOptions o;
        o.jit = jit;
        std::string err;
        engine_ = poyopc::Engine::Create(o, &err);
        if (!engine_) {
            std::fprintf(stderr, "Engine::Create: %s\n", err.c_str());
            std::exit(1);
        }
        state_ = std::make_unique<poyopc::State>();
        dog_ = std::thread([this] { Watch(); });
    }
    ~EngineRunner() {
        {
            std::lock_guard<std::mutex> l(m_);
            quit_ = true;
        }
        cv_.notify_all();
        dog_.join();
    }
    bool native() const { return poyopc::rt::GetEngineStats(*engine_).native; }
    poyopc::rt::EngineStats stats() const { return poyopc::rt::GetEngineStats(*engine_); }
    uint64_t timeouts = 0;

    Result Run(const Case& c) {
        Result r;
        r.id = c.id;
        for (const MemRange& w : cm_.Prepare(engine_->memory(), c, 0)) engine_->InvalidateRange(w.address, w.length);
        poyopc::State& s = *state_;
        bench::LoadRegState(s, c.init, c.start);
        const uint32_t end = c.EndPc();
        {
            std::lock_guard<std::mutex> l(m_);
            armedAt_ = NowNs();
            fired_ = false;
        }
        const poyopc::RunResult rr = engine_->Run(s, c.start);
        bool fired;
        {
            std::lock_guard<std::mutex> l(m_);
            armedAt_ = 0;
            fired = fired_;
        }
        if (rr.kind == poyopc::ExitKind::Invalid && s.pc == end) {
            r.status = Status::Ok;
        } else if (rr.kind == poyopc::ExitKind::Stopped || fired) {
            r.status = Status::Timeout;
            ++timeouts;
        } else {
            r.status = Status::Exception;
        }
        bench::SaveRegState(s, r.state);
        bench::CaseMemory::ReadRanges(engine_->memory(), c, r);
        return r;
    }

private:
    void Watch() {
        std::unique_lock<std::mutex> l(m_);
        while (!quit_) {
            cv_.wait_for(l, std::chrono::milliseconds(20));
            if (armedAt_ != 0 && !fired_ && NowNs() - armedAt_ > limitNs_) {
                fired_ = true;
                engine_->RequestStop();
            }
        }
    }
    std::unique_ptr<poyopc::Engine> engine_;
    std::unique_ptr<poyopc::State> state_;
    bench::CaseMemory cm_;
    uint64_t limitNs_;
    std::mutex m_;
    std::condition_variable cv_;
    bool quit_ = false, fired_ = false;
    uint64_t armedAt_ = 0;
    std::thread dog_;
};

// ---- classification ----------------------------------------------------------------------------------------------

std::string Family(const std::string& name) {
    const size_t colon = name.find(':');
    return colon == std::string::npos ? "?" : name.substr(0, colon);
}

// Mnemonics of a case name ("family: mn args ; mn args"), record-form dot kept.
std::set<std::string> Mnemonics(const std::string& name, size_t* count) {
    std::set<std::string> ms;
    const size_t colon = name.find(':');
    size_t p = colon == std::string::npos ? 0 : colon + 1;
    size_t n = 0;
    while (p < name.size()) {
        while (p < name.size() && name[p] == ' ') ++p;
        size_t e = p;
        while (e < name.size() && name[e] != ' ') ++e;
        if (e > p) {
            ms.insert(name.substr(p, e - p));
            ++n;
        }
        const size_t semi = name.find(" ; ", e);
        if (semi == std::string::npos) break;
        p = semi + 3;
    }
    if (count) *count = n;
    return ms;
}

bool HasPrefix(const std::set<std::string>& ms, const char* prefix) {
    for (const auto& m : ms)
        if (m.rfind(prefix, 0) == 0) return true;
    return false;
}

// The case addresses an uncached view: a register holds a 0xC/0xD address before or after (update forms leave the
// effective address in rA), or a MemInit sits there.
bool UncachedAddressing(const Case& c, const Result& after) {
    for (const uint32_t g : c.init.gpr)
        if (g >= 0xC0000000u && g < 0xE0000000u) return true;
    for (const uint32_t g : after.state.gpr)
        if (g >= 0xC0000000u && g < 0xE0000000u) return true;
    for (const MemInit& m : c.memInit)
        if (m.address >= 0xC0000000u) return true;
    return false;
}

// A conditional branch (bc / bclr / bcctr) testing an SO bit (BI % 4 == 3) in the case's code.
bool BranchOnSo(const std::string& name) {
    for (const char* mn : {"bc ", "bcl ", "bclr ", "bclrl ", "bcctr ", "bcctrl "}) {
        const size_t len = std::strlen(mn);
        for (size_t p = name.find(mn); p != std::string::npos; p = name.find(mn, p + len)) {
            if (p > 0 && name[p - 1] != ' ' && name[p - 1] != ':') continue;
            unsigned bo = 0, bi = 0;
            if (std::sscanf(name.c_str() + p + len, "%u,%u", &bo, &bi) == 2 && bi % 4 == 3) return true;
        }
    }
    return false;
}

// Any store mnemonic (st*, psq_st*, dcbz is not a store of a register value).
bool HasStore(const std::set<std::string>& ms) {
    for (const auto& m : ms)
        if (m.rfind("st", 0) == 0 || m.rfind("psq_st", 0) == 0) return true;
    return false;
}

// Field categories of a (poyo, dolphin) difference.
std::set<std::string> Fields(const Result& a, const Result& b) {
    std::set<std::string> f;
    if (a.status != b.status) f.insert(std::string("status ") + StatusName(a.status) + "/" + StatusName(b.status));
    const RegState& x = a.state;
    const RegState& y = b.state;
    for (int k = 0; k < 32; ++k)
        if (x.gpr[k] != y.gpr[k]) f.insert("gpr");
    const uint32_t fx = x.fpscr ^ y.fpscr;
    if (fx & kFpscrStatus) f.insert("fpscr status");
    if (fx & ~kFpscrStatus) f.insert("fpscr control");
    const uint32_t cx = x.cr ^ y.cr;
    for (int fld = 0; fld < 8; ++fld) {
        const uint32_t nib = (cx >> (28 - 4 * fld)) & 0xF;
        if (!nib) continue;
        if (fld == 1 && (fx & kFpscrStatus)) f.insert("cr1 (fpscr copy)");
        else if ((nib & 0xE) == 0) f.insert("cr SO");
        else f.insert(fld == 0 ? "cr0" : fld == 1 ? "cr1" : "cr2-7");
    }
    if (x.xer != y.xer) f.insert("xer");
    if (x.lr != y.lr || x.ctr != y.ctr) f.insert("lr/ctr");
    if (x.pc != y.pc) f.insert("pc");
    if (x.msr != y.msr) f.insert("msr");
    for (int k = 0; k < 32; ++k)
        for (int l = 0; l < 2; ++l) {
            const uint64_t p = x.fpr[k][l], q = y.fpr[k][l];
            if (p == q) continue;
            const char* lane = l ? "ps1" : "ps0";
            if (IsNaN64(p) && IsNaN64(q)) f.insert("fpr NaN payload");
            else if (IsNaN64(p) != IsNaN64(q)) f.insert(std::string("fpr.") + lane + " NaN/number");
            else f.insert(std::string("fpr.") + lane + " value");
        }
    for (size_t m = 0; m < a.mem.size() && m < b.mem.size(); ++m)
        if (a.mem[m].bytes != b.mem[m].bytes) f.insert("memory");
    return f;
}

// The residual category of a differing case (first rule that explains every differing field).
std::string Residual(const Case& c, const Result& poyo, const Result& dol, const std::set<std::string>& f) {
    const std::set<std::string> ms = Mnemonics(c.name, nullptr);
    const auto only = [&](std::initializer_list<const char*> allowed) {
        for (const auto& x : f) {
            bool ok = false;
            for (const char* a : allowed) ok |= x == a;
            if (!ok) return false;
        }
        return true;
    };
    if (dol.alerts > 0) return "Jit64 alert during the case (flags-locked carry / const-prop / asserts)";
    if (only({"fpr NaN payload"})) return "NaN payload";
    if (only({"fpr NaN payload", "fpscr status", "cr1 (fpscr copy)", "cr SO"})) return "bookkeeping (FPSCR status / CR SO) [+NaN]";
    if (HasPrefix(ms, "mffs") && only({"fpr.ps1 value", "fpr.ps1 NaN/number", "fpr NaN payload", "fpscr status",
                                       "cr1 (fpscr copy)"}))
        return "mffs ps1";
    if ((ms.count("rlwinm.") || ms.count("rlwnm.")) && only({"cr0", "cr SO", "pc", "gpr", "lr/ctr", "status ok/ok"}))
        return "rlwinm./rlwnm. wrap-mask CR0 (+merged branch)";
    if ((f.count("memory") || f.count("gpr") || f.count("fpr.ps0 value") || f.count("fpr.ps1 value")) &&
        UncachedAddressing(c, dol) && HasStore(ms))
        return "uncached sub-word store (+ values loaded back)";
    if (BranchOnSo(c.name) && only({"gpr", "cr SO", "pc", "lr/ctr", "xer"}))
        return "branch on an SO bit after a compare (Jit64 merged branch)";
    if (poyo.status != Status::Ok || dol.status != Status::Ok) return "status differs";
    return "OTHER";
}

struct Summary {
    size_t compared = 0, differ = 0;
    std::map<std::string, size_t> residual;                         // category -> cases
    std::map<std::string, std::map<std::string, size_t>> byFamily;  // family -> category -> cases
    std::map<std::string, size_t> otherFields;                      // field -> OTHER cases
    std::vector<std::string> otherExamples;
};

void Print(const char* title, const Summary& s) {
    std::printf("\n== %s: %zu compared, %zu differ\n", title, s.compared, s.differ);
    for (const auto& [k, v] : s.residual) std::printf("  %-62s %8zu\n", k.c_str(), v);
    if (!s.byFamily.empty()) {
        std::printf("  by family:\n");
        for (const auto& [fam, cats] : s.byFamily)
            for (const auto& [k, v] : cats) std::printf("    %-14s %-52s %7zu\n", fam.c_str(), k.c_str(), v);
    }
    if (!s.otherFields.empty()) {
        std::printf("  OTHER cases by differing field:\n");
        for (const auto& [k, v] : s.otherFields) std::printf("    %-30s %7zu\n", k.c_str(), v);
    }
    if (!s.otherExamples.empty()) {
        std::printf("  OTHER examples:\n");
        for (const auto& e : s.otherExamples) std::printf("%s", e.c_str());
    }
}

int Usage() {
    std::fprintf(stderr,
                 "usage: oracle_diff --cases FILE.cases --dolphin FILE.results [--engine interp|ir|native|all]\n"
                 "                   [--out FILE] [--nan-loose] [--ignore-fpscr-status] [--ignore-cr-so] [--max N]\n"
                 "                   [--quiet] [--summary] [--examples N] [--timeout-ms N]\n");
    return 2;
}

}  // namespace

int main(int argc, char** argv) {
    std::string casesPath, dolphinPath, outPath, engineArg = "interp";
    bool nanLoose = false, ignoreFpscrStatus = false, ignoreCrSo = false, quiet = false, summary = false;
    size_t maxShow = 50, examples = 5;
    double timeoutMs = 2000;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> const char* { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--cases") casesPath = next();
        else if (a == "--dolphin") dolphinPath = next();
        else if (a == "--out") outPath = next();
        else if (a == "--engine") engineArg = next();
        else if (a == "--nan-loose") nanLoose = true;
        else if (a == "--ignore-fpscr-status") ignoreFpscrStatus = true;
        else if (a == "--ignore-cr-so") ignoreCrSo = true;
        else if (a == "--max") maxShow = std::strtoul(next(), nullptr, 0);
        else if (a == "--quiet") quiet = true;
        else if (a == "--summary") summary = true;
        else if (a == "--examples") examples = std::strtoul(next(), nullptr, 0);
        else if (a == "--timeout-ms") timeoutMs = std::atof(next());
        else return Usage();
    }
    if (casesPath.empty()) return Usage();
    std::vector<std::string> engines;
    if (engineArg == "all") engines = {"interp", "ir", "native"};
    else if (engineArg == "interp" || engineArg == "ir" || engineArg == "native") engines = {engineArg};
    else return Usage();
    const bool anyEngine = engineArg != "interp";
    if (anyEngine) summary = true;
    if (anyEngine && std::find(engines.begin(), engines.end(), "interp") == engines.end())
        engines.insert(engines.begin(), "interp");  // the baseline the engines are also diffed against

    std::vector<uint8_t> file;
    std::vector<Case> cases;
    if (!ReadFile(casesPath.c_str(), file) || !ParseCases(file, cases)) {
        std::fprintf(stderr, "cannot read cases from %s\n", casesPath.c_str());
        return 1;
    }

    std::map<std::string, std::vector<Result>> results;
    for (const std::string& e : engines) {
        std::vector<Result>& mine = results[e];
        mine.reserve(cases.size());
        const uint64_t t0 = NowNs();
        std::string extra;
        if (e == "interp") {
            Runner runner;
            for (const Case& c : cases) mine.push_back(runner.Run(c));
        } else {
            EngineRunner runner(e == "native", timeoutMs);
            if (e == "native" && !runner.native())
                std::fprintf(stderr, "warning: no native backend linked: 'native' runs the IR interpreter\n");
            for (const Case& c : cases) mine.push_back(runner.Run(c));
            const poyopc::rt::EngineStats st = runner.stats();
            char buf[200];
            std::snprintf(buf, sizeof buf, " (nativeRegions %llu, irRegions %llu, irFallbacks %llu, shrinks %llu, "
                          "reclaims %llu, timeouts %llu)",
                          static_cast<unsigned long long>(st.nativeRegions),
                          static_cast<unsigned long long>(st.irRegions),
                          static_cast<unsigned long long>(st.irFallbacks), static_cast<unsigned long long>(st.shrinks),
                          static_cast<unsigned long long>(st.reclaims),
                          static_cast<unsigned long long>(runner.timeouts));
            extra = buf;
        }
        std::fprintf(stderr, "%s: %zu cases in %.2f s%s\n", e.c_str(), cases.size(), (NowNs() - t0) / 1e9,
                     extra.c_str());
        if (!outPath.empty()) {
            const std::string p = engines.size() == 1 ? outPath : outPath + "." + e;
            WriteFile(p.c_str(), BuildResultFile(mine, Engine::PoyoInterp));
        }
    }

    // Engines against the reference interpreter (exact, no tolerance).
    int rc = 0;
    for (const std::string& e : engines) {
        if (e == "interp") continue;
        const std::vector<Result>& mine = results[e];
        const std::vector<Result>& ref = results["interp"];
        size_t differ = 0;
        std::map<std::string, size_t> fields;
        std::vector<std::string> ex;
        for (size_t k = 0; k < cases.size(); ++k) {
            if (mine[k].status == Status::Timeout && ref[k].status == Status::Timeout) continue;
            const auto d = DiffResults(mine[k], ref[k], false);
            if (d.empty()) continue;
            ++differ;
            for (const auto& f : Fields(mine[k], ref[k])) ++fields[f];
            if (ex.size() < std::max<size_t>(examples, 10)) {
                std::string s = "    case " + std::to_string(cases[k].id) + " " + cases[k].name + "\n";
                for (size_t i = 0; i < d.size() && i < 6; ++i) s += "        " + e + " vs interp  " + d[i] + "\n";
                ex.push_back(s);
            }
        }
        std::printf("\n== %s vs PoyoPC interpreter (exact): %zu of %zu cases differ\n", e.c_str(), differ, cases.size());
        for (const auto& [k, v] : fields) std::printf("    %-30s %7zu\n", k.c_str(), v);
        for (const auto& s : ex) std::printf("%s", s.c_str());
        if (differ) rc = 1;
    }
    if (dolphinPath.empty()) return rc;

    std::vector<Result> ref;
    if (!ReadFile(dolphinPath.c_str(), file) || !ParseResults(file, ref)) {
        std::fprintf(stderr, "cannot read results from %s\n", dolphinPath.c_str());
        return 1;
    }
    std::map<uint32_t, const Result*> byId;
    for (const Result& r : ref) byId[r.id] = &r;
    for (const std::string& e : engines) {
        if (anyEngine && e == "interp" && engineArg != "all") continue;  // baseline only: not reported against Dolphin
        const std::vector<Result>& mine = results[e];
        size_t compared = 0, differ = 0, statusOnly = 0;
        Summary sum;
        if (!quiet && !summary) std::printf("\n== %s vs Dolphin\n", e.c_str());
        for (size_t k = 0; k < cases.size(); ++k) {
            auto it = byId.find(cases[k].id);
            if (it == byId.end()) continue;
            ++compared;
            Result a = mine[k], b = *it->second;
            if (a.status != Status::Ok || b.status != Status::Ok) {
                if (a.status != b.status) {
                    ++differ;
                    ++statusOnly;
                    ++sum.differ;
                    ++sum.residual["status differs"];
                    ++sum.byFamily[Family(cases[k].name)]["status differs"];
                    if (!quiet && !summary && differ <= maxShow)
                        std::printf("case %u %s\n    status: poyo %s vs dolphin %s\n", cases[k].id,
                                    cases[k].name.c_str(), StatusName(a.status), StatusName(b.status));
                }
                continue;
            }
            // Summary: classify the raw difference (no tolerance flags).
            if (!DiffResults(a, b, false).empty()) {
                const auto f = Fields(a, b);
                const std::string cat = Residual(cases[k], a, b, f);
                ++sum.differ;
                ++sum.residual[cat];
                ++sum.byFamily[Family(cases[k].name)][cat];
                if (cat == "OTHER") {
                    for (const auto& x : f) ++sum.otherFields[x];
                    if (sum.otherExamples.size() < examples) {
                        std::string s = "    case " + std::to_string(cases[k].id) + " " + cases[k].name + "\n";
                        for (const auto& l : DiffResults(a, b, false)) s += "        poyo vs dolphin  " + l + "\n";
                        sum.otherExamples.push_back(s);
                    }
                }
            }
            if (ignoreFpscrStatus) {
                a.state.fpscr &= ~kFpscrStatus;
                b.state.fpscr &= ~kFpscrStatus;
            }
            if (ignoreCrSo) {
                a.state.cr &= 0xEEEEEEEEu;
                b.state.cr &= 0xEEEEEEEEu;
            }
            const auto d = DiffResults(a, b, nanLoose);
            if (d.empty()) continue;
            ++differ;
            if (!quiet && !summary && differ <= maxShow) {
                std::printf("case %u %s\n", cases[k].id, cases[k].name.c_str());
                for (const auto& l : d) std::printf("    poyo vs dolphin  %s\n", l.c_str());
            }
        }
        sum.compared = compared;
        std::printf("%s vs Dolphin: %zu compared, %zu differ (%zu status only)%s\n", e.c_str(), compared, differ,
                    statusOnly,
                    nanLoose || ignoreFpscrStatus || ignoreCrSo ? " with the tolerance flags given" : "");
        if (summary) Print((e + " vs Dolphin, raw differences by residual category").c_str(), sum);
        if (differ) rc = 1;
    }
    return rc;
}
