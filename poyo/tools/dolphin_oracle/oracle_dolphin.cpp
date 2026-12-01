// SPDX-License-Identifier: GPL-2.0-or-later
//
// The Dolphin side of the oracle. See oracle_dolphin.h and README.md.
//
// How a case runs:
//   Jit64       - registers loaded into PowerPCState, the CPU state word set to Running, a CoreTiming
//                 event scheduled `budget` cycles ahead, then Jit64::Run() (Dolphin's own dispatcher
//                 loop, compiled blocks, block linking, BLR optimization, fastmem). The word after
//                 the case is `b .` (and every exception vector holds `b .`): Jit64 compiles that as
//                 an idle loop (CoreTiming::Idle), so time jumps to the stop event, whose callback
//                 sets the CPU state back to Stepping; the dispatcher then leaves at its next timing
//                 check. Code changes between cases are invalidated with JitInterface::InvalidateICache.
//   Interpreter - Interpreter::SingleStepInner() per instruction (what Interpreter::SingleStep does,
//                 without the CoreTiming slice), with the same exception check, until pc reaches the
//                 end, a vector, or the instruction budget.

#include "oracle_dolphin.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "Common/CommonTypes.h"
#include "Common/Config/Config.h"
#include "Common/CPUDetect.h"
#include "Common/FileUtil.h"
#include "Common/MsgHandler.h"
#include "Core/Config/MainSettings.h"
#include "Core/Config/SessionSettings.h"
#include "Core/ConfigManager.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HW/CPU.h"
#include "Core/HW/Memmap.h"
#include "Core/MemTools.h"
#include "Core/PowerPC/Interpreter/Interpreter.h"
#include "Core/PowerPC/JitInterface.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/System.h"
#include "UICommon/UICommon.h"

namespace oracle {
namespace {

Core::System* g_system = nullptr;
CoreTiming::EventType* g_stop_event = nullptr;
DolphinOptions g_opts;
int g_alerts = 0;
bool g_running = false;  // a case is executing
bool g_aborted = false;  // ... and hit an unknown instruction
std::vector<MemRange> g_dirty;  // ranges the previous case wrote / declared, zeroed before the next

constexpr u32 kBranchSelf = 0x48000000;  // b .
constexpr u32 kCodeWindow = kMaxCodeWords * 4;

void SetCpuState(CPU::State s);

bool AlertHandler(const char* caption, const char* text, bool yes_no, Common::MsgType style) {
    ++g_alerts;
    if (g_running && text && std::strstr(text, "Unknown instruction")) {
        // Executing a word Dolphin cannot decode (e.g. a branch into zeroed memory): Jit64 falls back
        // to the interpreter for each such word, and every one raises this alert. Stop the case: the
        // dispatcher leaves at the end of the current block (downcount 0, state not Running).
        g_aborted = true;
        SetCpuState(CPU::State::Stepping);
        g_system->GetPPCState().downcount = 0;
    }
    if (g_opts.verbose || g_alerts <= 3)
        std::fprintf(stderr, "[dolphin alert] %s: %s\n", caption ? caption : "", text ? text : "");
    // Answer like a user clicking "Ignore" / "Yes, continue": Dolphin goes on (an assert in Jit64's
    // emitter, for instance, then emits the instruction anyway). The count is reported per case.
    return true;
}

void SetCpuState(CPU::State s) {
    // The dispatcher reads this word directly (CPUManager::GetStatePtr is what Jit64 embeds); the
    // oracle is the only thread, so it writes it directly instead of going through the CPU thread
    // handshake of CPUManager::Run.
    *const_cast<CPU::State*>(g_system->GetCPU().GetStatePtr()) = s;
}

void StopCallback(Core::System&, u64, s64) { SetCpuState(CPU::State::Stepping); }

bool RangeValid(u32 address, u32 length) {
    return length == 0 || g_system->GetMemory().GetPointerForRange(address, length) != nullptr;
}

void ZeroRange(u32 address, u32 length) {
    if (length == 0 || !RangeValid(address, length)) return;
    g_system->GetMemory().Memset(address, 0, length);
}

void InvalidateCode(u32 address, u32 length) {
    if (length == 0) return;
    auto& ppc = g_system->GetPPCState();
    auto& jit = g_system->GetJitInterface();
    const u32 first = address & ~31u;
    const u32 last = (address + length - 1) & ~31u;
    for (u32 a = first;; a += 32) {
        ppc.iCache.Invalidate(g_system->GetMemory(), jit, a);
        if (a == last) break;
    }
    jit.InvalidateICache(first, last - first + 32, true);
}

void PlaceVectors() {
    auto& memory = g_system->GetMemory();
    for (u32 v = 0x100; v <= 0x1700; v += 0x100) memory.Write_U32(kBranchSelf, v);
}

void SetupWiiBs2() {
    // What Dolphin's BS2 emulation sets for a Wii title (CBoot::SetupMSR / SetupHID / SetupBAT,
    // private there): BATs 0x80000000 / 0x90000000 cached, 0xC0000000 / 0xD0000000 uncached.
    auto& ppc = g_system->GetPPCState();
    ppc.spr[SPR_IBAT0U] = 0x80001fff;
    ppc.spr[SPR_IBAT0L] = 0x00000002;
    ppc.spr[SPR_DBAT0U] = 0x80001fff;
    ppc.spr[SPR_DBAT0L] = 0x00000002;
    ppc.spr[SPR_DBAT1U] = 0xc0001fff;
    ppc.spr[SPR_DBAT1L] = 0x0000002a;
    ppc.spr[SPR_IBAT4U] = 0x90001fff;
    ppc.spr[SPR_IBAT4L] = 0x10000002;
    ppc.spr[SPR_DBAT4U] = 0x90001fff;
    ppc.spr[SPR_DBAT4L] = 0x10000002;
    ppc.spr[SPR_DBAT5U] = 0xd0001fff;
    ppc.spr[SPR_DBAT5L] = 0x1000002a;
    // HID0 0x0011c664 (Wii), HID2 0xe0000000 (PSE | WPE | LSQE), HID4 0x83900000 (Wii).
    HID0(ppc).BHT = 1;
    HID0(ppc).BTIC = 1;
    HID0(ppc).DCFA = 1;
    HID0(ppc).SPD = 1;
    HID0(ppc).DCFI = 1;
    HID0(ppc).DCE = 1;
    HID0(ppc).ICE = 1;
    HID0(ppc).NHR = 1;
    HID0(ppc).DPM = 1;
    HID2(ppc).PSE = 1;
    HID2(ppc).WPE = 1;
    HID2(ppc).LSQE = 1;
    HID4(ppc).L2CFI = 1;
    HID4(ppc).LPE = 1;
    HID4(ppc).ST0 = 1;
    HID4(ppc).SBE = 1;
    HID4(ppc).reserved_3 = 1;
    auto& mmu = g_system->GetMMU();
    mmu.DBATUpdated();
    mmu.IBATUpdated();
    ppc.msr.Hex = kDefaultMsr;
    g_system->GetPowerPC().MSRUpdated();
}

void LoadState(const Case& c) {
    auto& ppc = g_system->GetPPCState();
    const RegState& s = c.init;
    for (int i = 0; i < 32; ++i) ppc.gpr[i] = s.gpr[i];
    ppc.cr.Set(s.cr);
    LR(ppc) = s.lr;
    CTR(ppc) = s.ctr;
    ppc.SetXER(UReg_XER(s.xer));
    ppc.fpscr.Hex = s.fpscr;
    ppc.fprf_lazy = 0;
    PowerPC::RoundingModeUpdated(ppc);
    for (int i = 0; i < 8; ++i) ppc.spr[SPR_GQR0 + i] = s.gqr[i];
    for (int i = 0; i < 32; ++i) {
        ppc.ps[i].SetPS0(static_cast<u64>(s.fpr[i][0]));
        ppc.ps[i].SetPS1(static_cast<u64>(s.fpr[i][1]));
    }
    ppc.spr[SPR_SRR0] = 0;
    ppc.spr[SPR_SRR1] = 0;
    ppc.reserve = false;
    ppc.reserve_address = 0;
    ppc.Exceptions = 0;
    ppc.msr.Hex = s.msr;
    g_system->GetPowerPC().MSRUpdated();
    ppc.pc = c.start;
    ppc.npc = c.start;
}

void SaveState(RegState& s) {
    auto& ppc = g_system->GetPPCState();
    s = RegState{};
    for (int i = 0; i < 32; ++i) s.gpr[i] = ppc.gpr[i];
    s.cr = ppc.cr.Get();
    s.lr = LR(ppc);
    s.ctr = CTR(ppc);
    s.xer = ppc.GetXER().Hex;
    s.fpscr = ppc.CurrentFPSCR();
    s.msr = ppc.msr.Hex;
    for (int i = 0; i < 8; ++i) s.gqr[i] = ppc.spr[SPR_GQR0 + i];
    s.pc = ppc.pc;
    s.srr0 = ppc.spr[SPR_SRR0];
    s.srr1 = ppc.spr[SPR_SRR1];
    for (int i = 0; i < 32; ++i) {
        s.fpr[i][0] = ppc.ps[i].PS0AsU64();
        s.fpr[i][1] = ppc.ps[i].PS1AsU64();
    }
}

bool InVector(u32 pc) { return pc < 0x3000; }

bool PrepareMemory(const Case& c) {
    auto& memory = g_system->GetMemory();
    const u32 end = c.EndPc();
    if (c.code.size() > kMaxCodeWords || (c.start & 3) != 0 || !RangeValid(c.start, kCodeWindow + 4) ||
        !RangeValid(end, 4) || InVector(c.start & 0x3FFFFFFF))
        return false;
    for (const MemInit& m : c.memInit)
        if (!RangeValid(m.address, static_cast<u32>(m.bytes.size()))) return false;
    for (const MemRange& r : c.memRead)
        if (!RangeValid(r.address, r.length)) return false;

    // Invalidation translates effective addresses with the current MSR: a case that ended in an
    // exception left IR / DR off, so put the translated (BAT) view back first.
    auto& ppc = g_system->GetPPCState();
    ppc.msr.Hex = kDefaultMsr;
    g_system->GetPowerPC().MSRUpdated();

    for (const MemRange& r : g_dirty) {
        ZeroRange(r.address, r.length);
        InvalidateCode(r.address, r.length);
    }
    g_dirty.clear();
    ZeroRange(kDataBase, kDataSize);
    ZeroRange(kMem2DataBase, kDataSize);
    ZeroRange(c.start, kCodeWindow + 4);

    for (const MemInit& m : c.memInit) {
        memory.CopyToEmu(m.address, m.bytes.data(), m.bytes.size());
        g_dirty.push_back({m.address, static_cast<u32>(m.bytes.size())});
    }
    for (size_t i = 0; i < c.code.size(); ++i) memory.Write_U32(c.code[i], c.start + 4 * static_cast<u32>(i));
    if (memory.Read_U32(end) == 0) memory.Write_U32(kBranchSelf, end);  // the stop loop, unless code is there
    for (const MemRange& r : c.memRead) g_dirty.push_back(r);
    g_dirty.push_back({c.start, kCodeWindow + 4});
    g_dirty.push_back({end, 4});
    InvalidateCode(c.start, kCodeWindow + 4);
    InvalidateCode(end, 4);
    for (const MemInit& m : c.memInit) InvalidateCode(m.address, static_cast<u32>(m.bytes.size()));
    return true;
}

uint64_t NowNs() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}

void RunJit(const Case& c, Result& r, uint64_t* ns) {
    auto& core_timing = g_system->GetCoreTiming();
    auto* core = g_system->GetJitInterface().GetCore();
    const s64 budget = static_cast<s64>(c.MaxInstructions()) * 8 + 10000;
    core_timing.RemoveEvent(g_stop_event);
    core_timing.ScheduleEvent(budget, g_stop_event);
    SetCpuState(CPU::State::Running);
    g_running = true;
    const uint64_t t0 = NowNs();
    core->Run();
    if (ns) *ns = NowNs() - t0;
    g_running = false;
    SetCpuState(CPU::State::Stepping);
    core_timing.RemoveEvent(g_stop_event);
    const u32 pc = g_system->GetPPCState().pc;
    r.instructions = 0;
    if (g_aborted)
        r.status = Status::Aborted;
    else if (pc == c.EndPc())
        r.status = Status::Ok;
    else if (InVector(pc))
        r.status = Status::Exception;
    else
        r.status = Status::Timeout;
}

void RunInterpreter(const Case& c, Result& r, uint64_t* ns) {
    auto& ppc = g_system->GetPPCState();
    auto& interp = g_system->GetInterpreter();
    auto& power_pc = g_system->GetPowerPC();
    const u32 end = c.EndPc();
    const u32 max = c.MaxInstructions();
    u32 n = 0;
    r.status = Status::Timeout;
    g_running = true;
    const uint64_t t0 = NowNs();
    while (true) {
        if (g_aborted) {
            r.status = Status::Aborted;
            break;
        }
        if (ppc.pc == end) {
            r.status = Status::Ok;
            break;
        }
        if (InVector(ppc.pc)) {
            r.status = Status::Exception;
            break;
        }
        if (n >= max) break;
        interp.SingleStepInner();
        ++n;
        if (ppc.Exceptions != 0) {
            power_pc.CheckExceptions();
            ppc.pc = ppc.npc;
        }
    }
    if (ns) *ns = NowNs() - t0;
    g_running = false;
    r.instructions = n;
}

// Loads the registers, runs the (already prepared) case and collects the result.
Result RunPrepared(const Case& c, Engine engine, uint64_t* ns) {
    Result r;
    r.id = c.id;
    const int alerts_before = g_alerts;
    g_aborted = false;
    LoadState(c);
    if (engine == Engine::Jit64)
        RunJit(c, r, ns);
    else
        RunInterpreter(c, r, ns);
    SaveState(r.state);
    auto& memory = g_system->GetMemory();
    for (const MemRange& m : c.memRead) {
        MemDump d;
        d.address = m.address;
        d.bytes.resize(m.length);
        memory.CopyFromEmu(d.bytes.data(), m.address, m.length);
        r.mem.push_back(std::move(d));
    }
    r.alerts = static_cast<uint32_t>(g_alerts - alerts_before);
    if (g_alerts != alerts_before && g_opts.verbose)
        std::fprintf(stderr, "case %u (%s): %d Dolphin alert(s)\n", c.id, c.name.c_str(), g_alerts - alerts_before);
    return r;
}

}  // namespace

bool DolphinInit(const DolphinOptions& opts) {
    g_opts = opts;
    Common::RegisterMsgAlertHandler(AlertHandler);
    Common::SetEnableAlert(true);

    if (opts.userDir.empty()) {
        std::fprintf(stderr, "dolphin_oracle: a scratch user directory is required\n");
        return false;
    }
    UICommon::SetUserDirectory(opts.userDir);
    Config::Init();
    SConfig::Init();

    // P+ gameplay rollback settings (NetPlayServer pins Dolphin's defaults; Brawl has no GameSettings
    // INI): FPRF off, accurate NaNs off, no float / divide-by-zero exceptions, MMU off, fastmem on,
    // FMA as the host has it, accurate fmadds on (default), icache on (default).
    Config::SetCurrent(Config::MAIN_FPRF, opts.fprf);
    Config::SetCurrent(Config::MAIN_ACCURATE_NANS, opts.accurateNaNs);
    Config::SetCurrent(Config::MAIN_FLOAT_EXCEPTIONS, false);
    Config::SetCurrent(Config::MAIN_DIVIDE_BY_ZERO_EXCEPTIONS, false);
    Config::SetCurrent(Config::MAIN_MMU, false);
    Config::SetCurrent(Config::MAIN_FASTMEM, opts.fastmem);
    Config::SetCurrent(Config::MAIN_ENABLE_DEBUGGING, false);
    Config::SetCurrent(Config::MAIN_SYNC_ON_SKIP_IDLE, false);  // no GPU / FIFO here
    Config::SetCurrent(Config::MAIN_CPU_CORE, PowerPC::CPUCore::JIT64);
    if (opts.useFma >= 0) Config::SetCurrent(Config::SESSION_USE_FMA, opts.useFma != 0);

    Core::DeclareAsCPUThread();
    g_system = &Core::System::GetInstance();
    g_system->SetIsWii(true);
    g_system->Initialize();

    EMM::InstallExceptionHandler();
    g_system->GetCoreTiming().Init();
    g_system->GetMemory().Init();
    g_system->GetPowerPC().Init(PowerPC::CPUCore::JIT64);
    if (g_system->GetJitInterface().GetCore() == nullptr) {
        std::fprintf(stderr, "dolphin_oracle: Jit64 did not initialise\n");
        return false;
    }
    g_stop_event = g_system->GetCoreTiming().RegisterEvent("PoyoOracleStop", StopCallback);
    SetupWiiBs2();
    PlaceVectors();
    InvalidateCode(0, 0x2000);
    SetCpuState(CPU::State::Stepping);
    return true;
}

void DolphinShutdown() {
    if (!g_system) return;
    g_system->GetPowerPC().Shutdown();
    g_system->GetMemory().Shutdown();
    g_system->GetCoreTiming().Shutdown();
    EMM::UninstallExceptionHandler();
    Core::UndeclareAsCPUThread();
    SConfig::Shutdown();
    Config::Shutdown();
    g_system = nullptr;
}

Result DolphinRun(const Case& c, Engine engine) {
    if (!PrepareMemory(c)) {
        Result r;
        r.id = c.id;
        r.status = Status::Skipped;
        return r;
    }
    return RunPrepared(c, engine, nullptr);
}

BenchRun DolphinBench(const Case& c, Engine engine, int repeat) {
    BenchRun b;
    if (!PrepareMemory(c)) {
        b.result.id = c.id;
        b.result.status = Status::Skipped;
        return b;
    }
    b.result = RunPrepared(c, engine, &b.coldNs);
    if (b.result.status != Status::Ok) return b;
    auto& memory = g_system->GetMemory();
    for (int k = 0; k < repeat; ++k) {
        // Same bytes as the cold run saw (the code bytes too), so nothing compiled goes stale: no invalidation.
        for (const MemInit& m : c.memInit) memory.CopyToEmu(m.address, m.bytes.data(), m.bytes.size());
        uint64_t ns = 0;
        const Result w = RunPrepared(c, engine, &ns);
        b.warmNs.push_back(ns);
        if (w.status != b.result.status || !DiffResults(w, b.result, false).empty()) b.consistent = false;
    }
    return b;
}

std::string DolphinConfigSummary() {
    char buf[512];
    std::snprintf(buf, sizeof(buf),
                  "FPRF=%d AccurateNaNs=%d FloatExceptions=%d DivByZeroExceptions=%d MMU=%d Fastmem=%d "
                  "FastmemArena=%d UseFMA=%d (host FMA=%d) AccurateFmadds=%d DisableICache=%d Wii=%d",
                  Config::Get(Config::MAIN_FPRF), Config::Get(Config::MAIN_ACCURATE_NANS),
                  Config::Get(Config::MAIN_FLOAT_EXCEPTIONS), Config::Get(Config::MAIN_DIVIDE_BY_ZERO_EXCEPTIONS),
                  Config::Get(Config::MAIN_MMU), Config::Get(Config::MAIN_FASTMEM),
                  Config::Get(Config::MAIN_FASTMEM_ARENA), Config::Get(Config::SESSION_USE_FMA),
                  cpu_info.bFMA, Config::Get(Config::MAIN_ACCURATE_FMADDS),
                  Config::Get(Config::MAIN_DISABLE_ICACHE), g_system ? g_system->IsWii() : 0);
    return buf;
}

}  // namespace oracle
