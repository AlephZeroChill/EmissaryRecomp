// SPDX-License-Identifier: GPL-2.0-or-later
//
// oracle_tool: the Dolphin-free half of the oracle. Generates case files, prints them, and diffs two
// result files (e.g. Dolphin Jit64 against PoyoPC's interpreter, or Jit64 against Dolphin's
// Interpreter).
//
//   oracle_tool gen  [--family NAME|all] [--count N] [--seed S] -o FILE
//   oracle_tool list
//   oracle_tool show FILE.cases [--id N]
//   oracle_tool results FILE.results [--id N]
//   oracle_tool diff A.results B.results [--cases FILE.cases] [--nan-loose] [--max N]

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "case_gen.h"
#include "oracle_protocol.h"

using namespace oracle;

namespace {

int Usage() {
    std::fprintf(stderr,
                 "usage:\n"
                 "  oracle_tool gen [--family NAME|all] [--count N] [--seed S] -o FILE\n"
                 "  oracle_tool list\n"
                 "  oracle_tool show FILE.cases [--id N]\n"
                 "  oracle_tool results FILE.results [--id N]\n"
                 "  oracle_tool diff A.results B.results [--cases FILE.cases] [--nan-loose] [--max N]\n");
    return 2;
}

void PrintState(const RegState& s) {
    for (int i = 0; i < 32; ++i) std::printf("r%-2d %08x%s", i, s.gpr[i], (i % 8 == 7) ? "\n" : "  ");
    std::printf("cr %08x lr %08x ctr %08x xer %08x fpscr %08x msr %08x\n", s.cr, s.lr, s.ctr, s.xer, s.fpscr, s.msr);
    std::printf("gqr");
    for (int i = 0; i < 8; ++i) std::printf(" %08x", s.gqr[i]);
    std::printf("\n");
    for (int i = 0; i < 32; ++i)
        std::printf("f%-2d %016llx %016llx%s", i, static_cast<unsigned long long>(s.fpr[i][0]),
                    static_cast<unsigned long long>(s.fpr[i][1]), (i % 2 == 1) ? "\n" : "   ");
}

int CmdGen(int argc, char** argv) {
    std::string family = "all", out;
    gen::GenOptions o;
    for (int i = 0; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--family" && i + 1 < argc) family = argv[++i];
        else if (a == "--count" && i + 1 < argc) o.count = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 0));
        else if (a == "--seed" && i + 1 < argc) o.seed = std::strtoull(argv[++i], nullptr, 0);
        else if (a == "-o" && i + 1 < argc) out = argv[++i];
        else return Usage();
    }
    if (out.empty()) return Usage();
    std::vector<Case> cases;
    if (family == "all") {
        cases = gen::GenerateAll(o);
    } else {
        gen::Family f;
        if (!gen::FamilyFromName(family, f)) {
            std::fprintf(stderr, "unknown family %s (oracle_tool list)\n", family.c_str());
            return 2;
        }
        cases = gen::Generate(f, o);
    }
    if (!WriteFile(out.c_str(), BuildCaseFile(cases))) {
        std::fprintf(stderr, "cannot write %s\n", out.c_str());
        return 1;
    }
    std::printf("%zu cases -> %s\n", cases.size(), out.c_str());
    return 0;
}

int CmdShow(int argc, char** argv) {
    if (argc < 1) return Usage();
    long id = -1;
    for (int i = 1; i < argc; ++i)
        if (!std::strcmp(argv[i], "--id") && i + 1 < argc) id = std::strtol(argv[++i], nullptr, 0);
    std::vector<uint8_t> file;
    std::vector<Case> cases;
    if (!ReadFile(argv[0], file) || !ParseCases(file, cases)) {
        std::fprintf(stderr, "cannot read cases from %s\n", argv[0]);
        return 1;
    }
    for (const Case& c : cases) {
        if (id >= 0 && c.id != static_cast<uint32_t>(id)) continue;
        std::printf("case %u: %s\n  start %08x end %08x max %u, %zu words, %zu mem inits, %zu mem reads\n", c.id,
                    c.name.c_str(), c.start, c.EndPc(), c.MaxInstructions(), c.code.size(), c.memInit.size(),
                    c.memRead.size());
        if (id >= 0) {
            for (size_t i = 0; i < c.code.size(); ++i) std::printf("  %08zx: %08x\n", c.start + 4 * i, c.code[i]);
            PrintState(c.init);
        }
    }
    return 0;
}

int CmdShowResults(int argc, char** argv) {
    if (argc < 1) return Usage();
    long id = -1;
    for (int i = 1; i < argc; ++i)
        if (!std::strcmp(argv[i], "--id") && i + 1 < argc) id = std::strtol(argv[++i], nullptr, 0);
    std::vector<uint8_t> file;
    std::vector<Result> results;
    Engine e{};
    if (!ReadFile(argv[0], file) || !ParseResults(file, results, &e)) {
        std::fprintf(stderr, "cannot read results from %s\n", argv[0]);
        return 1;
    }
    std::printf("engine %s, %zu results\n", e == Engine::Jit64 ? "jit64" : e == Engine::Interpreter ? "dolphin-interpreter" : "poyo-interp", results.size());
    for (const Result& r : results) {
        if (id >= 0 && r.id != static_cast<uint32_t>(id)) continue;
        std::printf("case %u: %s pc %08x srr0 %08x srr1 %08x instructions %u\n", r.id, StatusName(r.status), r.state.pc,
                    r.state.srr0, r.state.srr1, r.instructions);
        if (id >= 0) {
            PrintState(r.state);
            for (const MemDump& m : r.mem) {
                std::printf("mem %08x (%zu bytes):", m.address, m.bytes.size());
                for (size_t i = 0; i < m.bytes.size() && i < 64; ++i) std::printf("%s%02x", i % 16 ? " " : "\n  ", m.bytes[i]);
                std::printf("\n");
            }
        }
    }
    return 0;
}

int CmdDiff(int argc, char** argv) {
    if (argc < 2) return Usage();
    bool nanLoose = false;
    size_t maxShow = 50;
    std::string casesPath;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--nan-loose") nanLoose = true;
        else if (a == "--max" && i + 1 < argc) maxShow = std::strtoul(argv[++i], nullptr, 0);
        else if (a == "--cases" && i + 1 < argc) casesPath = argv[++i];
        else return Usage();
    }
    std::vector<uint8_t> fa, fb;
    std::vector<Result> ra, rb;
    if (!ReadFile(argv[0], fa) || !ParseResults(fa, ra) || !ReadFile(argv[1], fb) || !ParseResults(fb, rb)) {
        std::fprintf(stderr, "cannot read result files\n");
        return 1;
    }
    std::map<uint32_t, std::string> names;
    if (!casesPath.empty()) {
        std::vector<uint8_t> fc;
        std::vector<Case> cases;
        if (ReadFile(casesPath.c_str(), fc) && ParseCases(fc, cases))
            for (const Case& c : cases) names[c.id] = c.name;
    }
    std::map<uint32_t, const Result*> byId;
    for (const Result& r : rb) byId[r.id] = &r;
    size_t diffs = 0, compared = 0;
    for (const Result& a : ra) {
        auto it = byId.find(a.id);
        if (it == byId.end()) continue;
        ++compared;
        const auto d = DiffResults(a, *it->second, nanLoose);
        if (d.empty()) continue;
        if (++diffs <= maxShow) {
            std::printf("case %u %s\n", a.id, names.count(a.id) ? names[a.id].c_str() : "");
            for (const auto& l : d) std::printf("    %s\n", l.c_str());
        }
    }
    std::printf("%zu compared, %zu differ%s\n", compared, diffs, nanLoose ? " (NaN payloads ignored)" : "");
    return diffs ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) return Usage();
    const std::string cmd = argv[1];
    if (cmd == "gen") return CmdGen(argc - 2, argv + 2);
    if (cmd == "show") return CmdShow(argc - 2, argv + 2);
    if (cmd == "diff") return CmdDiff(argc - 2, argv + 2);
    if (cmd == "results") return CmdShowResults(argc - 2, argv + 2);
    if (cmd == "list") {
        for (gen::Family f : gen::AllFamilies())
            std::printf("%s%s\n", gen::FamilyName(f), gen::IsDirected(f) ? " (directed)" : "");
        return 0;
    }
    return Usage();
}
