// SPDX-License-Identifier: GPL-2.0-or-later
//
// PoyoPC oracle case generator: random and directed PowerPC 750CL instruction sequences per
// instruction family, as oracle::Case values (oracle_protocol.h). Dependency-free C++20; usable from
// the oracle and from PoyoPC tests. Deterministic: the same (family, count, seed) gives the same cases
// on every host.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "oracle_protocol.h"

namespace oracle::gen {

enum class Family : uint32_t {
    IntArith,     // add/sub/neg/mul/div with carries, overflow (OE) and record forms, logical, extsb/h, cntlzw
    IntSpecial,   // directed: every XO / logical op over a table of special integer pairs
    Rotate,       // rlwinm / rlwnm / rlwimi / slw / srw / sraw / srawi (+ record)
    CompareCr,    // cmp / cmpl / cmpi / cmpli, CR logic, mcrf, mcrxr, mfcr, mtcrf, mtxer/mfxer
    Branch,       // b / bl / bc (all BO forms, CTR), bclr / bcctr (+ LK), loops with bdnz
    LoadStore,    // integer loads / stores incl. update, indexed, byte-reversed, string, multiple, dcbz
    FpLoadStore,  // lfs / lfd / stfs / stfd (+u, x), stfiwx with special values
    FpDouble,     // fadd fsub fmul fdiv fmadd fmsub fnmadd fnmsub fneg fabs fnabs fmr (+ record)
    FpSingle,     // fadds ... fnmadds, frsp
    FpSpecial,    // directed: double / single / paired arithmetic over pairs of special values
    FpRounding,   // directed: tie and near-tie values through frsp / single ops under all RN, NI on/off
    FpEstimate,   // fres, frsqrte, ps_res, ps_rsqrte
    FpConvert,    // fctiw, fctiwz (+ stfiwx), frsp
    FpCompare,    // fcmpu, fcmpo, fsel, ps_cmpu0/1, ps_cmpo0/1, ps_sel
    Fpscr,        // mffs, mtfsf, mtfsfi, mtfsb0, mtfsb1, mcrfs, with arithmetic after them
    Paired,       // ps_* arithmetic, merges, sums, muls/madds
    Quantized,    // psq_l / psq_lu / psq_lx / psq_lux / psq_st / psq_stu / psq_stx / psq_stux, all GQR types / scales
    Mixed,        // random mixes of the non-memory families (register allocation pressure)
    Count
};

const char* FamilyName(Family f);
bool FamilyFromName(const std::string& name, Family& out);
std::vector<Family> AllFamilies();
// Directed families enumerate their table; `count` caps them (0 = whole table).
bool IsDirected(Family f);

struct GenOptions {
    uint64_t seed = 1;
    uint32_t count = 200;    // cases per family (directed: cap, 0 = all)
    uint32_t firstId = 0;    // ids are firstId, firstId + 1, ...
    uint32_t start = kDefaultStart;
};

std::vector<Case> Generate(Family f, const GenOptions& opts);
// Every family, `opts.count` cases each (directed ones: their whole table when count is 0).
std::vector<Case> GenerateAll(const GenOptions& opts);

// A small table of special double bit patterns (zeros, denormals, inf, QNaN / SNaN payloads, single
// boundaries, ties) used by the FP families; exposed for tests.
const std::vector<uint64_t>& SpecialDoubles();
const std::vector<uint32_t>& SpecialInts();

}  // namespace oracle::gen
