// SPDX-License-Identifier: GPL-2.0-or-later
//
// gc_host: a GameCube disc on Poyo with the hardware emulated at the register level, so the game's own SDK (OS, DVD,
// VI, PAD, AX, GX) runs unmodified. See README.md.
//
// One Machine: the guest CPU state, Poyo's engine, the devices' registers (in Poyo's MMIO backing, which guest loads
// read), and two host threads. The CPU thread runs guest code (Machine::Run), takes Poyo's exits and delivers
// exceptions; the MMIO store handler runs on it. The timer thread advances the devices that move with time (the video
// beam, the audio sample counter and DMA, the decrementer) and asks the CPU thread to stop when an interrupt is due.
// `mu` guards what both threads touch: the interrupt causes and the timed device state.
#pragma once

#include "ax.h"
#include "gx_fifo.h"
#include "mem/guest_memory.h"
#include "poyo/engine.h"
#include "poyo/state.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace gc {

using Clock = std::chrono::steady_clock;

extern bool g_verbose;
void Log(const char* fmt, ...);  // device notes, with --verbose

inline uint32_t Be32(const uint8_t* p) {
    return (uint32_t{p[0]} << 24) | (uint32_t{p[1]} << 16) | (uint32_t{p[2]} << 8) | p[3];
}

// PI interrupt causes (INTSR bits).
enum : uint32_t {
    INT_DI = 1u << 2, INT_SI = 1u << 3, INT_EXI = 1u << 4, INT_AI = 1u << 5, INT_DSP = 1u << 6, INT_VI = 1u << 8,
    INT_PE_TOKEN = 1u << 9, INT_PE_FINISH = 1u << 10,
};

// A plain disc image (.iso / .gcm).
class Disc {
public:
    bool Open(const char* path);
    bool Read(uint64_t offset, void* dst, size_t size);
    uint32_t Read32(uint64_t offset);
    ~Disc();

private:
    FILE* f_ = nullptr;
    std::mutex mu_;
};

// A controller's state as the SI reports it: buttons (PAD_BUTTON_* bits), the sticks (0x80 centred) and the analog
// triggers.
struct PadInput {
    uint16_t buttons = 0;
    uint8_t stick[2] = {0x80, 0x80}, cstick[2] = {0x80, 0x80}, trigger[2] = {0, 0};
};

// What the machine shows and plays, and where its controllers come from (live.cpp: a window through Aurora). Every
// call is on the CPU thread except Audio, which the timer thread makes.
class Frontend {
public:
    virtual ~Frontend() = default;
    // GX FIFO bytes, in order, as the graphics processor receives them.
    virtual void Fifo(const uint8_t* bytes, uint32_t size) = 0;
    // A frame's XFB copy was sent: show it and read the controllers. False once the user has closed the window.
    virtual bool Frame(PadInput pads[4]) = 0;
    // What the audio DMA plays: `frames` interleaved left / right samples at `rate` Hz.
    virtual void Audio(const int16_t* lr, uint32_t frames, uint32_t rate) = 0;
};

struct Options {
    double seconds = 0;          // 0: until killed
    bool ir = false;             // Poyo's IR interpreter instead of native code
    bool dumpThreads = false;    // the OS thread list at exit
    bool status = true;          // the status line once a second
    std::string dffPath;         // record frames [dffFrom, dffFrom + dffCount) as a FIFO log
    uint32_t dffFrom = 0, dffCount = 0;
};

class Machine {
public:
    // A controller script step: from XFB copy `frame`, for `frames` frames, port `port` holds `buttons` and (x >= 0)
    // its main stick at (x, y).
    struct PadStep {
        uint64_t frame;
        int port;
        uint16_t buttons;
        uint32_t frames;
        int x, y;
    };

    bool Init(const char* discPath, const Options& options);
    bool Boot();
    int Run();
    std::vector<PadStep> padScript;
    Frontend* frontend = nullptr;  // none: headless
    AxHle& ax() { return ax_; }
    uint8_t* GuestRam() { return mem_->base(); }  // MEM1, physical address 0

private:
    // ---- machine.cpp: time, memory, interrupts, exceptions, the CPU and timer threads, boot
    // The guest clock: wall time since boot less what the guest never got to use (Poyo building code on demand, the
    // front end presenting a frame). The devices keep time by it, as Dolphin keeps time from the CPU's cycles: a host
    // stall then holds the console's timers with the guest instead of letting one fire between two of its
    // instructions (an alarm set just before a thread sleeps on it would wake no one, and the thread sleeps forever).
    // Time points on it are t0_ + guest time. Monotonic; any thread.
    Clock::time_point GuestNow() const;
    void HostStall(bool begin);  // the CPU thread doing host work (the front end): guest time stands still
    uint64_t Tb() const;  // the time base (40.5 MHz) from guest time
    uint8_t* Mm(uint32_t reg) { return mem_->MmioHost(0xCC000000u | (reg & 0xFFFFu)); }
    void W16(uint32_t reg, uint16_t v) { uint8_t* p = Mm(reg); p[0] = uint8_t(v >> 8); p[1] = uint8_t(v); }
    void W32(uint32_t reg, uint32_t v) { W16(reg, uint16_t(v >> 16)); W16(reg + 2, uint16_t(v)); }
    uint16_t R16(uint32_t reg) { const uint8_t* p = Mm(reg); return uint16_t((p[0] << 8) | p[1]); }
    uint32_t R32(uint32_t reg) { return (uint32_t{R16(reg)} << 16) | R16(reg + 2); }
    void RamWrite(uint32_t phys, const void* src, uint32_t size);
    void RamRead(uint32_t phys, void* dst, uint32_t size);
    uint32_t Ram32(uint32_t phys);
    void RamW32(uint32_t phys, uint32_t v);

    void SetCause(uint32_t bit, bool on);  // with mu held (or on the CPU thread before the timer runs)
    void PiWrite(uint32_t off, uint32_t v);
    void Exception(uint32_t vector, uint32_t srr1Extra = 0);
    void CheckInterrupts();
    void Store(uint32_t address, const uint8_t* bytes, uint32_t size);
    void Note(uint32_t address, uint32_t size, uint64_t v);
    void TimerLoop();
    // Completions the hardware takes time for (a DVD transfer, an ARAM DMA, the DSP finishing a command list), with
    // Dolphin's timings, raised by the timer thread when due, with mu_ held. Done at once, a completion can reach the
    // guest between its request and its wait for it, and the wakeup is lost (a thread that starts a read and then
    // sleeps until the callback wakes it sleeps forever).
    enum class Done { Di, Aram, AxList };
    void Defer(Clock::duration after, Done what);
    void RunDeferred(Clock::time_point now);
    void Report(Clock::time_point now);
    void DumpThreads();
    static void StoreThunk(void* user, uint32_t address, const uint8_t* bytes, uint32_t size) noexcept;
    static uint64_t TimebaseThunk(void* user) noexcept;
    static bool SprRead(void* user, uint32_t spr, uint32_t* value) noexcept;
    static void SprWrite(void* user, uint32_t spr, uint32_t value) noexcept;
    uint32_t DecNow() const { return decValue_ - static_cast<uint32_t>(Tb() - decTb_); }

    // ---- video.cpp: VI, CP / PE and the GX FIFO
    uint32_t ViHlw();
    uint32_t ViHalflines();
    double ViHalflineSeconds();
    void ViUpdate();
    void ViInterrupts();
    void ViWrite16(uint32_t off, uint16_t v);
    void CpWrite16(uint32_t off, uint16_t v);
    void PeWrite16(uint32_t off, uint16_t v);
    void PeInterrupts();
    void PeBp(uint8_t reg, uint32_t v);
    void FifoWrite(const uint8_t* bytes, uint32_t size);
    static void BpThunk(void* user, uint8_t reg, uint32_t v, bool fromDl);

    // ---- io.cpp: DI, SI (controllers), EXI (IPL)
    void DiWrite(uint32_t off, uint32_t v);
    void DiInterrupts();
    void DiCommand();
    void PadFrame(uint64_t frame);
    void PadWords(int port, uint32_t* hi, uint32_t* lo) const;
    void SiFillPads();
    void SiWrite(uint32_t off, uint32_t v);
    void SiTransfer(uint32_t chan, uint32_t outLen);
    struct ExiChan {
        uint32_t csr = 0;
        int cs = -1;  // selected device
        uint32_t cmd = 0;
        int cmdBytes = 0;
        uint32_t cursor = 0;
    };
    void SramInit();
    uint8_t IplByte(ExiChan& c, uint8_t data);
    void ExiWrite(uint32_t off, uint32_t v);
    void ExiInterrupts();

    // ---- audio.cpp: AI, DSP (mailboxes, microcode protocols), ARAM DMA, audio DMA
    enum class Ucode { Rom, Init, Ax };
    uint32_t AiCount(Clock::time_point now);
    void AiWrite(uint32_t off, uint32_t v);
    void AiTimer(Clock::time_point now);
    void DspShowMail();
    void DspPush(uint32_t mail, bool irq);
    void DspPop();
    void DspInterrupts();
    void SetUcode(Ucode u);
    void DspMail(uint32_t mail);
    void DspWrite16(uint32_t off, uint16_t v);
    void DspTimer(Clock::time_point now);
    void AidPlay(Clock::time_point now);
    static void AxWrite(void* user, uint32_t phys, const void* src, uint32_t size);

    Options opt_;
    Disc disc_;
    std::unique_ptr<poyo::Engine> eng_;
    poyo::GuestMemory* mem_ = nullptr;
    poyo::State st_{};
    GxFifo fifo_;
    std::mutex mu_;
    std::condition_variable timerCv_;
    std::atomic<bool> quit_{false};
    Clock::time_point t0_;
    uint64_t tbPreset_ = 0;
    std::map<std::string, uint64_t> unhandled_;  // MMIO writes with no model, each noted once
    uint64_t stallAtBoot_ = 0;                      // Poyo's StallNanos at t0_
    std::atomic<int64_t> hostStallSince_{0};        // steady_clock ns (0: none)
    std::atomic<uint64_t> hostStallTotal_{0};
    mutable std::atomic<int64_t> lastGuestNs_{0};   // keeps GuestNow monotonic
    std::vector<std::pair<Clock::time_point, Done>> deferred_;  // mu_; guest time

    // CPU loop counters
    uint64_t exceptions_[16] = {};
    double idleSeconds_ = 0;

    // PI
    uint32_t piCause_ = 0, piMask_ = 0;
    uint32_t piFifoBase_ = 0, piFifoEnd_ = 0, piFifoWptr_ = 0;
    std::atomic<bool> irqPending_{false};

    // decrementer
    uint32_t decValue_ = 0;
    uint64_t decTb_ = 0;
    bool decArmed_ = false;
    std::atomic<bool> decPending_{false};

    // VI
    uint32_t viDi_[4] = {};
    uint64_t viLastHalfline_ = 0;

    // SI
    PadInput pads_[4];      // what the SI reports
    PadInput livePads_[4];  // the front end's, at the last frame
    bool presentPending_ = false;  // an XFB copy went to the front end: show it at the next stop

    // EXI
    ExiChan exi_[3];
    uint8_t sram_[0x44] = {};  // RTC, then the 64-byte SRAM
    std::string uart_;

    // AI
    uint32_t aiBase_ = 0;
    Clock::time_point aiSince_{};
    Clock::time_point aiFineUntil_{};
    bool aiPlaying_ = false;

    // DSP, ARAM, audio DMA
    Ucode ucode_ = Ucode::Rom;
    std::deque<uint32_t> toCpu_;  // DSP -> CPU mails
    uint32_t lastMail_ = 0;
    uint16_t cpuMailHi_ = 0;
    uint32_t romNext_ = 0, romRam_ = 0, romLen_ = 0;
    int axState_ = 0;  // 0: waiting for a command list's size, 1: its address, 2: the next task mail
    uint32_t axListWords_ = 0;
    AxHle ax_;
    uint64_t axLists_ = 0;
    uint16_t dspcr_ = 0x0804;  // Halt | DSPInit
    uint64_t initCodeClearTb_ = 0;
    std::vector<uint8_t> aram_ = std::vector<uint8_t>(16u << 20);
    uint32_t aidBlocks_ = 0;
    Clock::time_point aidNext_{};
    bool aidOn_ = false;
};

}  // namespace gc
