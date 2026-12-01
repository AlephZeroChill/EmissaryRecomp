// SPDX-License-Identifier: GPL-2.0-or-later
//
// dolphin_oracle: runs PowerPC instruction sequences inside Brawl Online's Dolphin.
//
//   dolphin_oracle run --cases FILE --engine jit64|interp|both --out PREFIX [common options]
//       writes PREFIX.jit64.results and / or PREFIX.interp.results
//   dolphin_oracle selftest [--family NAME|all] [--count N] [--seed S] [--cases FILE]
//                           [--dump-cases FILE] [--report FILE] [--examples N] [common options]
//       runs every case under Jit64 and the Interpreter and catalogues their differences
//   dolphin_oracle bench --cases FILE --out PREFIX [--engine jit64|interp|both] [--repeat N] [common options]
//       times every case: a cold run (blocks invalidated, includes compilation) and N warm runs (memory restored,
//       blocks kept); writes PREFIX.<engine>.results (cold run) and PREFIX.<engine>.bench.csv
//       (id,name,status,consistent,cold_ns,warm_ns as ';'-separated nanoseconds); see tools/bench
//
// common options: --user-dir DIR (scratch Dolphin user dir; default <exe dir>/oracle-user)
//                 --fprf  --accurate-nans  --fma 0|1  --no-fastmem  --verbose

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

#include "case_gen.h"
#include "oracle_dolphin.h"
#include "oracle_protocol.h"

using namespace oracle;

namespace {

int Usage() {
    std::fprintf(stderr,
                 "usage:\n"
                 "  dolphin_oracle run --cases FILE --engine jit64|interp|both --out PREFIX [options]\n"
                 "  dolphin_oracle selftest [--family NAME|all] [--count N] [--seed S] [--cases FILE]\n"
                 "                          [--dump-cases FILE] [--report FILE] [--examples N] [options]\n"
                 "  dolphin_oracle bench --cases FILE --out PREFIX [--engine jit64|interp|both] [--repeat N] [options]\n"
                 "options: --user-dir DIR --fprf --accurate-nans --fma 0|1 --no-fastmem --verbose --trace\n");
    return 2;
}

std::string ExeDir() {
    char buf[4096];
    const ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) return ".";
    buf[n] = 0;
    std::string s = buf;
    const size_t slash = s.rfind('/');
    return slash == std::string::npos ? "." : s.substr(0, slash);
}

double Now() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool g_trace = false;

std::vector<Result> RunAll(const std::vector<Case>& cases, Engine e, double* seconds) {
    std::vector<Result> out;
    out.reserve(cases.size());
    const double t0 = Now();
    for (const Case& c : cases) {
        if (g_trace) {
            std::fprintf(stderr, "run %s case %u: %s\n", e == Engine::Jit64 ? "jit64" : "interp", c.id, c.name.c_str());
            std::fflush(stderr);
        }
        out.push_back(DolphinRun(c, e));
    }
    if (seconds) *seconds = Now() - t0;
    return out;
}

// ---- Self-test catalogue ------------------------------------------------------------------------

const char* const kFpscrBits[32] = {"RN0", "RN1", "NI", "XE", "ZE", "UE", "OE", "VE", "VXCVI", "VXSQRT", "VXSOFT",
                                    "res20", "FPRF4(U)", "FPRF3(E)", "FPRF2(G)", "FPRF1(L)", "FPRF0(C)", "FI", "FR",
                                    "VXVC", "VXIMZ", "VXZDZ", "VXIDI", "VXISI", "VXSNAN", "XX", "ZX", "UX", "OX",
                                    "VX", "FEX", "FX"};

std::string FpscrBitNames(uint32_t mask) {
    std::string s;
    for (int b = 31; b >= 0; --b)
        if (mask & (1u << b)) {
            if (!s.empty()) s += "|";
            s += kFpscrBits[b];
        }
    return s;
}

std::string Mnemonics(const std::string& name, std::string* family) {
    const size_t colon = name.find(':');
    if (family) *family = colon == std::string::npos ? "?" : name.substr(0, colon);
    std::set<std::string> ms;
    size_t p = colon == std::string::npos ? 0 : colon + 1;
    size_t count = 0;
    while (p < name.size()) {
        while (p < name.size() && name[p] == ' ') ++p;
        size_t e = p;
        while (e < name.size() && name[e] != ' ') ++e;
        if (e > p) {
            std::string m = name.substr(p, e - p);
            if (!m.empty() && m.back() == '.') m.pop_back();
            if (m.size() > 1 && m.back() == 'o' && (m == "addo" || m == "addco" || m == "addeo" || m == "addmeo" ||
                                                     m == "addzeo" || m == "subfo" || m == "subfco" || m == "subfeo" ||
                                                     m == "subfmeo" || m == "subfzeo" || m == "nego" || m == "mullwo" ||
                                                     m == "divwo" || m == "divwuo"))
                m.pop_back();
            ms.insert(m);
            ++count;
        }
        const size_t semi = name.find(" ; ", e);
        if (semi == std::string::npos) break;
        p = semi + 3;
    }
    std::string s;
    for (const auto& m : ms) s += (s.empty() ? "" : ",") + m;
    if (count > 1) s = "[seq] " + s;
    return s;
}

struct Category {
    uint64_t count = 0;
    uint32_t fpscrMask = 0;
    std::vector<std::string> examples;
};

struct FamilyStats {
    uint64_t total = 0, same = 0, nanOnly = 0, bookkeeping = 0, other = 0, skipped = 0, statusDiff = 0;
};

// FPSCR bits Jit64 does not maintain under P+ settings (FPRF off, no FP exceptions): the sticky
// exception bits, their summaries, FR / FI and FPRF.
constexpr uint32_t kFpscrStatus = 0xFFFFF700u;

// Classifies the differences of one case into categories. Prefix "A:" = NaN payload / sign only,
// "B:" = Jit64's known bookkeeping approximations (CR SO bits, FPSCR status bits and the CR1 copy of
// them), "C:" = everything else.
std::vector<std::string> Classify(const Result& j, const Result& i, uint32_t* fpscrMask) {
    std::set<std::string> cats;
    if (j.status != i.status) cats.insert(std::string("C:status ") + StatusName(j.status) + "/" + StatusName(i.status));
    const RegState& a = j.state;
    const RegState& b = i.state;
    for (int k = 0; k < 32; ++k)
        if (a.gpr[k] != b.gpr[k]) cats.insert("C:gpr");
    const uint32_t fx = a.fpscr ^ b.fpscr;
    if (fx) {
        *fpscrMask |= fx;
        if (fx & kFpscrStatus) cats.insert("B:fpscr status bits");
        if (fx & ~kFpscrStatus) cats.insert("C:fpscr control bits");
    }
    const uint32_t cx = a.cr ^ b.cr;
    for (int f = 0; f < 8; ++f) {
        const uint32_t nib = (cx >> (28 - 4 * f)) & 0xF;
        if (!nib) continue;
        if (f == 1 && (fx & kFpscrStatus)) cats.insert("B:cr1 (copy of FPSCR status)");
        else if ((nib & 0xE) == 0) cats.insert("B:cr SO bit(s) only");
        else cats.insert(f == 0 ? "C:cr0 LT/GT/EQ" : f == 1 ? "C:cr1 LT/GT/EQ" : "C:cr2-7 LT/GT/EQ");
    }
    if (a.xer != b.xer) cats.insert("C:xer");
    if (a.lr != b.lr || a.ctr != b.ctr) cats.insert("C:lr/ctr");
    if (a.pc != b.pc) cats.insert("C:pc");
    if (a.msr != b.msr) cats.insert("C:msr");
    for (int k = 0; k < 32; ++k)
        for (int l = 0; l < 2; ++l) {
            const uint64_t x = a.fpr[k][l], y = b.fpr[k][l];
            if (x == y) continue;
            const char* lane = l ? "ps1" : "ps0";
            std::string c;
            if (IsNaN64(x) && IsNaN64(y)) c = std::string("A:fpr.") + lane + " NaN payload/sign";
            else if (IsNaN64(x) != IsNaN64(y)) c = std::string("C:fpr.") + lane + " NaN vs number";
            else if (((x | y) & 0x7FFFFFFFFFFFFFFFull) == 0) c = std::string("C:fpr.") + lane + " sign of zero";
            else c = std::string("C:fpr.") + lane + " value";
            cats.insert(c);
        }
    for (size_t m = 0; m < j.mem.size() && m < i.mem.size(); ++m)
        if (j.mem[m].bytes != i.mem[m].bytes) cats.insert("C:memory");
    return {cats.begin(), cats.end()};
}

// 0 = only NaN payloads, 1 = NaN payloads and Jit64 bookkeeping, 2 = something else.
int Severity(const std::vector<std::string>& cats) {
    int s = 0;
    for (const auto& c : cats) s = std::max(s, c[0] == 'A' ? 0 : c[0] == 'B' ? 1 : 2);
    return s;
}

std::string FormatExample(const Case& c, const Result& j, const Result& i) {
    std::string s = "case " + std::to_string(c.id) + ": " + c.name + "\n";
    char line[256];
    // inputs of the registers the code touches are not tracked; print FPR / GPR inputs that differ in output
    const auto d = DiffResults(j, i, false);
    for (const auto& l : d) {
        // l looks like "f5.ps0: A vs B": add the inputs of f1..f3 for FP cases once
        s += "      jit64 vs interp  " + l + "\n";
    }
    std::snprintf(line, sizeof(line), "      inputs: fpscr %08x  f1 %016llx/%016llx  f2 %016llx/%016llx  f3 %016llx/%016llx\n",
                  c.init.fpscr, static_cast<unsigned long long>(c.init.fpr[1][0]),
                  static_cast<unsigned long long>(c.init.fpr[1][1]), static_cast<unsigned long long>(c.init.fpr[2][0]),
                  static_cast<unsigned long long>(c.init.fpr[2][1]), static_cast<unsigned long long>(c.init.fpr[3][0]),
                  static_cast<unsigned long long>(c.init.fpr[3][1]));
    s += line;
    return s;
}

// ---- Benchmark ----------------------------------------------------------------------------------------------------

int Bench(const std::vector<Case>& cases, const std::string& engine, const std::string& outPrefix, int repeat) {
    int rc = 0;
    for (const char* e : {"jit64", "interp"}) {
        if (engine != "both" && engine != e) continue;
        const Engine en = std::strcmp(e, "jit64") == 0 ? Engine::Jit64 : Engine::Interpreter;
        std::vector<Result> results;
        std::string csv = "id,name,status,consistent,cold_ns,warm_ns\n";
        std::fprintf(stderr, "%-24s %-9s %12s %12s %12s %12s %s\n", "case", "status", "cold ms", "warm med ms",
                     "warm min ms", "warm max ms", "consistent");
        for (const Case& c : cases) {
            BenchRun b = DolphinBench(c, en, repeat);
            std::vector<uint64_t> w = b.warmNs;
            std::sort(w.begin(), w.end());
            const double med = w.empty() ? 0.0
                               : w.size() % 2 ? static_cast<double>(w[w.size() / 2])
                                              : 0.5 * static_cast<double>(w[w.size() / 2 - 1] + w[w.size() / 2]);
            std::fprintf(stderr, "%-24s %-9s %12.3f %12.3f %12.3f %12.3f %s%s\n", c.name.c_str(),
                         StatusName(b.result.status), b.coldNs / 1e6, med / 1e6, w.empty() ? 0.0 : w.front() / 1e6,
                         w.empty() ? 0.0 : w.back() / 1e6, b.consistent ? "yes" : "NO",
                         b.result.alerts ? " (alerts)" : "");
            csv += std::to_string(c.id) + "," + c.name + "," + StatusName(b.result.status) + "," +
                   (b.consistent ? "1" : "0") + "," + std::to_string(b.coldNs) + ",";
            for (size_t i = 0; i < b.warmNs.size(); ++i) csv += (i ? ";" : "") + std::to_string(b.warmNs[i]);
            csv += "\n";
            results.push_back(std::move(b.result));
        }
        const std::string rpath = outPrefix + "." + e + ".results";
        const std::string cpath = outPrefix + "." + e + ".bench.csv";
        if (!WriteFile(rpath.c_str(), BuildResultFile(results, en)) ||
            !WriteFile(cpath.c_str(), std::vector<uint8_t>(csv.begin(), csv.end()))) {
            std::fprintf(stderr, "cannot write %s / %s\n", rpath.c_str(), cpath.c_str());
            rc = 1;
        }
        std::fprintf(stderr, "%s: %zu cases -> %s, %s\n", e, cases.size(), rpath.c_str(), cpath.c_str());
    }
    return rc;
}

int SelfTest(const std::vector<Case>& cases, const std::string& reportPath, size_t maxExamples) {
    double tj = 0, ti = 0;
    const std::vector<Result> rj = RunAll(cases, Engine::Jit64, &tj);
    const std::vector<Result> ri = RunAll(cases, Engine::Interpreter, &ti);

    std::map<std::string, FamilyStats> fams;
    std::map<std::string, Category> byFamily;  // "family | category"
    std::map<std::string, Category> byInsn;    // "mnemonic | category" (single-instruction cases)
    std::map<std::string, uint64_t> statusCounts;
    std::vector<std::string> alertCases;
    for (size_t k = 0; k < cases.size(); ++k) {
        const Case& c = cases[k];
        std::string fam;
        const std::string mn = Mnemonics(c.name, &fam);
        FamilyStats& fs = fams[fam];
        ++fs.total;
        statusCounts[std::string("jit64 ") + StatusName(rj[k].status)]++;
        statusCounts[std::string("interp ") + StatusName(ri[k].status)]++;
        if ((rj[k].alerts || ri[k].alerts) && alertCases.size() < 50)
            alertCases.push_back("case " + std::to_string(c.id) + " (jit64 " + std::to_string(rj[k].alerts) +
                                 ", interp " + std::to_string(ri[k].alerts) + "): " + c.name);
        if (rj[k].status == Status::Skipped || ri[k].status == Status::Skipped) {
            ++fs.skipped;
            continue;
        }
        uint32_t mask = 0;
        const auto cats = Classify(rj[k], ri[k], &mask);
        if (cats.empty()) {
            ++fs.same;
            continue;
        }
        const int sev = Severity(cats);
        if (sev == 0) ++fs.nanOnly;
        else if (sev == 1) ++fs.bookkeeping;
        else ++fs.other;
        if (rj[k].status != ri[k].status) ++fs.statusDiff;
        const bool single = mn.rfind("[seq]", 0) != 0;
        for (const auto& cat : cats) {
            Category& e = byFamily[fam + " | " + cat];
            ++e.count;
            if (cat.find("fpscr") != std::string::npos) e.fpscrMask |= mask;
            if (e.examples.size() < maxExamples) e.examples.push_back(FormatExample(c, rj[k], ri[k]));
            if (single) {
                Category& d = byInsn[mn + " | " + cat];
                ++d.count;
                if (cat.find("fpscr") != std::string::npos) d.fpscrMask |= mask;
                if (d.examples.size() < maxExamples) d.examples.push_back(FormatExample(c, rj[k], ri[k]));
            }
        }
    }

    std::string rep;
    char line[512];
    std::snprintf(line, sizeof(line), "Dolphin oracle self-test: Jit64 vs Interpreter, %zu cases\n%s\n\n", cases.size(),
                  DolphinConfigSummary().c_str());
    rep += line;
    std::snprintf(line, sizeof(line), "throughput: Jit64 %.0f cases/s (%.2f s), Interpreter %.0f cases/s (%.2f s)\n\n",
                  cases.size() / std::max(tj, 1e-9), tj, cases.size() / std::max(ti, 1e-9), ti);
    rep += line;
    for (const auto& [k, v] : statusCounts) {
        std::snprintf(line, sizeof(line), "  status %-20s %llu\n", k.c_str(), static_cast<unsigned long long>(v));
        rep += line;
    }
    rep += "\nclasses: A = NaN payload / sign only; B = A plus Jit64 bookkeeping only (CR SO bits, FPSCR status\n"
           "bits FX/FEX/VX*/OX/UX/ZX/XX/FR/FI/FPRF, CR1 copy of them); C = anything else\n"
           "per family:        total identical  only-A  A+B-only  C(other) status-diff skipped\n";
    FamilyStats tot;
    for (const auto& [f, st] : fams) {
        std::snprintf(line, sizeof(line), "  %-14s %7llu %7llu %7llu %9llu %9llu %9llu %7llu\n", f.c_str(),
                      static_cast<unsigned long long>(st.total), static_cast<unsigned long long>(st.same),
                      static_cast<unsigned long long>(st.nanOnly), static_cast<unsigned long long>(st.bookkeeping),
                      static_cast<unsigned long long>(st.other),
                      static_cast<unsigned long long>(st.statusDiff), static_cast<unsigned long long>(st.skipped));
        rep += line;
        tot.total += st.total;
        tot.same += st.same;
        tot.nanOnly += st.nanOnly;
        tot.bookkeeping += st.bookkeeping;
        tot.other += st.other;
        tot.statusDiff += st.statusDiff;
        tot.skipped += st.skipped;
    }
    std::snprintf(line, sizeof(line), "  %-14s %7llu %7llu %7llu %9llu %9llu %9llu %7llu\n\n", "TOTAL",
                  static_cast<unsigned long long>(tot.total), static_cast<unsigned long long>(tot.same),
                  static_cast<unsigned long long>(tot.nanOnly), static_cast<unsigned long long>(tot.bookkeeping),
                  static_cast<unsigned long long>(tot.other),
                  static_cast<unsigned long long>(tot.statusDiff), static_cast<unsigned long long>(tot.skipped));
    rep += line;
    if (!alertCases.empty()) {
        rep += "cases that raised Dolphin alerts (answered 'ignore'):\n";
        for (const auto& l : alertCases) rep += "  " + l + "\n";
        rep += "\n";
    }

    auto table = [&](const char* title, const std::map<std::string, Category>& m) {
        rep += title;
        for (const auto& [k, v] : m) {
            std::snprintf(line, sizeof(line), "  %-60s %7llu", k.c_str(), static_cast<unsigned long long>(v.count));
            rep += line;
            if (v.fpscrMask) rep += "   bits: " + FpscrBitNames(v.fpscrMask);
            rep += "\n";
        }
        rep += "\n";
    };
    table("differences by family (cases with a difference in that field):\n", byFamily);
    table("differences by instruction (single-instruction cases only):\n", byInsn);
    rep += "examples by instruction:\n";
    for (const auto& [k, v] : byInsn) {
        rep += "  [" + k + "]\n";
        for (const auto& e : v.examples) rep += "    " + e;
    }
    rep += "\nexamples by family:\n";
    for (const auto& [k, v] : byFamily) {
        rep += "  [" + k + "]\n";
        for (const auto& e : v.examples) rep += "    " + e;
    }
    std::fputs(rep.c_str(), stdout);
    if (!reportPath.empty()) {
        std::vector<uint8_t> bytes(rep.begin(), rep.end());
        WriteFile(reportPath.c_str(), bytes);
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) return Usage();
    const std::string mode = argv[1];
    DolphinOptions dopts;
    dopts.userDir = ExeDir() + "/oracle-user";
    std::string casesPath, outPrefix, engine = "both", family = "all", dumpPath, reportPath;
    gen::GenOptions g;
    g.count = 200;
    size_t examples = 3;
    int repeat = 9;
    bool engineGiven = false;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> const char* { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--cases") casesPath = next();
        else if (a == "--out") outPrefix = next();
        else if (a == "--engine") engine = next(), engineGiven = true;
        else if (a == "--repeat") repeat = std::atoi(next());
        else if (a == "--family") family = next();
        else if (a == "--count") g.count = static_cast<uint32_t>(std::strtoul(next(), nullptr, 0));
        else if (a == "--seed") g.seed = std::strtoull(next(), nullptr, 0);
        else if (a == "--dump-cases") dumpPath = next();
        else if (a == "--report") reportPath = next();
        else if (a == "--examples") examples = std::strtoul(next(), nullptr, 0);
        else if (a == "--user-dir") dopts.userDir = next();
        else if (a == "--fprf") dopts.fprf = true;
        else if (a == "--accurate-nans") dopts.accurateNaNs = true;
        else if (a == "--fma") dopts.useFma = std::atoi(next());
        else if (a == "--no-fastmem") dopts.fastmem = false;
        else if (a == "--verbose") dopts.verbose = true;
        else if (a == "--trace") g_trace = true;
        else return Usage();
    }

    std::vector<Case> cases;
    if (!casesPath.empty()) {
        std::vector<uint8_t> file;
        if (!ReadFile(casesPath.c_str(), file) || !ParseCases(file, cases)) {
            std::fprintf(stderr, "cannot read cases from %s\n", casesPath.c_str());
            return 1;
        }
    } else if (mode == "selftest") {
        if (family == "all") {
            cases = gen::GenerateAll(g);
        } else {
            gen::Family f;
            if (!gen::FamilyFromName(family, f)) {
                std::fprintf(stderr, "unknown family %s\n", family.c_str());
                return 2;
            }
            cases = gen::Generate(f, g);
        }
    } else {
        return Usage();
    }
    if (!dumpPath.empty()) WriteFile(dumpPath.c_str(), BuildCaseFile(cases));

    int rc = 0;
    // Dolphin runs on its own thread, as its CPU thread does (Jit64's stack guard for the BLR
    // optimization wants a thread stack of known bounds).
    std::thread worker([&] {
        if (!DolphinInit(dopts)) {
            rc = 1;
            return;
        }
        std::fprintf(stderr, "dolphin_oracle: %s\n", DolphinConfigSummary().c_str());
        if (mode == "run") {
            if (outPrefix.empty()) {
                rc = Usage();
            } else {
                for (const char* e : {"jit64", "interp"}) {
                    if (engine != "both" && engine != e) continue;
                    const Engine en = std::strcmp(e, "jit64") == 0 ? Engine::Jit64 : Engine::Interpreter;
                    double t = 0;
                    const auto res = RunAll(cases, en, &t);
                    const std::string path = outPrefix + "." + e + ".results";
                    if (!WriteFile(path.c_str(), BuildResultFile(res, en))) {
                        std::fprintf(stderr, "cannot write %s\n", path.c_str());
                        rc = 1;
                    }
                    size_t nonOk = 0;
                    for (const auto& r : res) nonOk += r.status != Status::Ok;
                    std::fprintf(stderr, "%s: %zu cases in %.2f s (%.0f cases/s), %zu not ok -> %s\n", e, cases.size(),
                                 t, cases.size() / std::max(t, 1e-9), nonOk, path.c_str());
                }
            }
        } else if (mode == "selftest") {
            rc = SelfTest(cases, reportPath, examples);
        } else if (mode == "bench") {
            rc = outPrefix.empty() ? Usage() : Bench(cases, engineGiven ? engine : "jit64", outPrefix, repeat);
        } else {
            rc = Usage();
        }
        DolphinShutdown();
    });
    worker.join();
    return rc;
}
