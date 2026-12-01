// Poyo public API: an Engine runs guest PowerPC code on guest State and guest memory, compiling it to host code
// (or, without a native backend, interpreting its IR). The embedder (an HLE runtime) owns the State objects (one per
// guest thread / fiber), registers host functions for guest addresses (hooks), and gets control back on host exits.
#pragma once

#include "poyo/state.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace poyo {

class GuestMemory;

enum class ExitKind : uint8_t {
    Returned,   // Call: the guest function returned
    Syscall,    // sc; state.pc = the instruction after it
    Rfi,        // rfi; state.pc = SRR0
    Trap,       // tw / twi taken; state.pc = the trap
    Invalid,    // undecodable word at state.pc, or state.pc outside the fetchable range [0x80000000, 0xA0000000)
                // (Dolphin's boot IBATs; no ISI is emulated: the embedder may raise one)
    HookExit,   // a hook asked to leave (state as the hook left it)
    Stopped,    // RequestStop()
};

struct RunResult {
    ExitKind kind = ExitKind::Returned;
};

// What the engine does after a hook.
enum class HookResult : uint8_t {
    Return,       // return to LR, as the guest function's blr would (the hook stood in for the whole function)
    ContinueAt,   // continue at state.pc (the hook set it; LR and the host return stack are left as they are)
    RunOriginal,  // run the guest code at the hooked pc as if it were not hooked (wrappers, mid-function hooks); a
                  // later branch or fall-through back to the hooked pc fires the hook again
    Exit,         // the current Run / Call returns ExitKind::HookExit (state as the hook left it)
};

// A host function registered for a guest pc (HLE). It runs whenever guest execution reaches the pc: by a call or
// branch from anywhere, by falling through from the previous instruction, or as the entry of a Run / Call (a hooked
// pc is a region boundary, so compiled code never runs past it). state.pc is the hooked pc when it is called. It
// reads arguments from / writes results to the State like the guest code would (r3.., f1..). It may call Run / Call
// (nested activations), SetHook / ClearHook, InvalidateRange / Write and Flush, and may switch guest fibers (another
// fiber's Run / Call may then run on this host thread and even drop all compiled code: this one's suspended frames
// stay valid). Must not throw.
using HookFn = HookResult (*)(State& state, void* user) noexcept;

// A guest store into the MMIO window (layout.h kMmioOffset: guest 0xCC000000-0xCDFFFFFF in any view). `address` is
// the guest address the store used; `bytes` are the stored bytes in guest (big-endian) order; `size` is 1, 2, 4 or 8
// for scalar stores, 32 for dcbz (zeros at the line, address = line start), anything up to 32 for others (psq_st
// writes its quantized size). Poyo does not write the window's backing: the handler does what the device does and,
// when later loads must read something, writes it through GuestMemory::MmioHost. Without a handler these stores are
// dropped. Called on the thread running the guest code, from compiled code (or the interpreters): it must not call
// Run / Call, switch guest fibers or wait for another guest thread. Must not throw.
//
// Write-gather pipe (EngineOptions::gatherPipeAddress): stores whose address is the pipe's (any view of it, any size,
// psq_st / stfs / stfd after their conversions) are not handed over one by one. They append their big-endian bytes to
// a buffer the activation owns (compiled code inline when the address is a compile-time constant, the slow path
// otherwise), and the handler receives each run of them as one call: `address` = gatherPipeAddress exactly as
// configured, `bytes` the run's bytes in program order, `size` 1 .. kGatherPipeBufferBytes. A store whose address only
// overlaps the pipe address, or lies elsewhere in the pipe's page, is an ordinary MMIO store. Ordering rule: whenever
// Poyo calls into the embedder (this handler for any other store, a hook, the time base) or a Run / Call returns,
// every earlier pipe store of that activation has been delivered first. So the handler sees the pipe and every other
// MMIO store in program order, and a hook or the code after Run / Call sees no pending pipe bytes. (A buffer also
// drains when full.) The buffer and its cursor are per activation (Run / Call, and the State it runs), so host
// threads running guest code at once never share one; each delivers its runs on its own thread.
using StoreHandler = void (*)(void* user, uint32_t address, const uint8_t* bytes, uint32_t size) noexcept;

// Most bytes one gather-pipe run delivers to the StoreHandler (the activation's buffer).
inline constexpr uint32_t kGatherPipeBufferBytes = 4096;

// Time base source callback for mftb. Must not throw.
using TimebaseFn = uint64_t (*)(void* user) noexcept;

struct EngineOptions {
    uint64_t codeBytes = 256ull << 20;  // code arena
    uint64_t dataBytes = 32ull << 20;   // data arena
    bool jit = true;                    // false: run the IR interpreter (no native code)
    uint64_t hostStackBudget = 512u << 10;  // host stack bytes guest calls may nest into before the return stack resets
    // Local disk cache of compiled host code, keyed by the guest words it was compiled from (empty: none). A
    // subdirectory per engine build / host / CPU-feature set is created inside; several processes may share it.
    // Records are only used after their guest words compare equal to guest memory.
    // SECURITY: records contain native executable machine code verified only with a non-cryptographic integrity
    // checksum (not a MAC/signature). `diskCacheDir` MUST be a private, local, trusted directory writable only by
    // the current user — never point it at world-writable storage or load untrusted/downloaded cache packs.
    std::string diskCacheDir;
    uint32_t compileThreads = 0;        // Precompile worker threads (0: hardware threads - 1, at least 1, at most 16)
    // Guest address of a write-gather pipe in the MMIO window (StoreHandler), e.g. 0xCC008000 for the GX FIFO; 0: none
    // (every MMIO store reaches the handler on its own). Create fails for an address outside the window.
    uint32_t gatherPipeAddress = 0;
    // Dragoon (Tier 2 optimizing compiler): applies SDA (r2/r13) specialization, interprocedural dead-on-call StoreReg
    // elimination, software byte-swap folding, loop-aware block layout, and contiguous hugepage zone placement.
    // When dragoonThreshold == 0 (default), on-demand regions compile directly through Dragoon with zero per-call
    // Baseline countdown overhead, and boot-precompiled SDA regions upgrade once when r2/r13 initialize.
    // Setting dragoonThreshold > 0 enables per-region countdown promotion from Baseline to Dragoon.
    bool dragoon = true;
    uint32_t dragoonThreshold = 0;
};

// Counters of the code cache, ahead-of-time compilation and the disk cache.
struct CompileStats {
    bool diskCache = false;          // a disk cache is open
    uint64_t compiled = 0;           // regions compiled to host code (on demand + Precompile)
    uint64_t precompiled = 0;        // of which by Precompile workers
    uint64_t diskLoaded = 0;         // regions installed from the disk cache instead of compiled
    uint64_t diskRejected = 0;       // disk records for a pc whose words no longer match memory (or corrupt ones)
    uint64_t diskStored = 0;         // records queued for the disk cache
    uint64_t diskEntries = 0;        // records the disk cache index knows (this and other processes)
    uint64_t unportable = 0;         // compiled regions that cannot be stored (they still run)
    uint64_t precompileSkipped = 0;  // Precompile pcs that already had code (or a hook) or changed meanwhile
    uint64_t dragoonCompiled = 0;    // regions compiled with Dragoon (direct + promoted)
    uint64_t dragoonPromoted = 0;    // hot Baseline regions promoted to Dragoon
    uint64_t dragoonCodeBytes = 0;   // bytes currently occupied in the Dragoon hot zone
};

class Engine {
public:
    static std::unique_ptr<Engine> Create(const EngineOptions& options, std::string* error = nullptr) noexcept;
    virtual ~Engine() = default;

    virtual GuestMemory& memory() noexcept = 0;
    virtual const GuestMemory& memory() const noexcept = 0;

    // Calls the guest function at `pc` (LR = a sentinel) and returns when it returns, or on an exit.
    // An activation (Run / Call) keeps engine bookkeeping in its State until it returns: a hook may start a nested one
    // with the same State, but activations suspended on different guest fibers need a State each.
    virtual RunResult Call(State& state, uint32_t pc) noexcept = 0;
    // Runs from `pc` until an exit (a guest that never exits never returns).
    virtual RunResult Run(State& state, uint32_t pc) noexcept = 0;

    // Registers (or replaces) the hook at pc; null fn clears it. Compiled code that decoded the word at pc is dropped
    // (regions now end there), also while it is on a host stack: it notices when a call it made returns. Thread-safe;
    // code another host thread is executing at that moment may still run past the pc once.
    virtual void SetHook(uint32_t pc, HookFn fn, void* user) noexcept = 0;
    // Fast-path hook for pure C leaf callbacks that never call back into the Engine (Run / Call / SetHook / ClearHook /
    // Flush), never switch fibers, and never modify State::gqr or State::fpscr. When fn returns HookResult::Return,
    // skips the per-call running-counter handshake, FPSCR reload and GQR re-check (pending gather-pipe bytes are still
    // drained before calling fn); returning HookResult::RunOriginal / ContinueAt / Exit falls back to the normal path.
    virtual void SetLeafHook(uint32_t pc, HookFn fn, void* user) noexcept = 0;
    virtual void ClearHook(uint32_t pc) noexcept = 0;
    // Receives guest stores into the MMIO window (StoreHandler). Thread-safe; null: such stores are dropped.
    virtual void SetStoreHandler(StoreHandler fn, void* user) noexcept = 0;

    // Guest memory written by the host (DMA, HLE copies, loaders): drops compiled code that decoded those bytes.
    // Thread-safe. Writes through GuestMemory::Write must be followed by this when they may hit code.
    virtual void InvalidateRange(uint32_t address, uint32_t size) noexcept = 0;
    // Like InvalidateRange, but skips dropping regions whose decoded instruction bytes still match their compiled
    // hash (use for HLE ICInvalidateRange and bulk host writes / rollback restores that may touch code pages without
    // modifying the instructions themselves).
    virtual void InvalidateIfChanged(uint32_t address, uint32_t size) noexcept = 0;
    // Host write of guest memory that may hold code (loaders, Gecko patches, DMA into code): copies the bytes that
    // land in RAM and invalidates, under the engine lock, so it is race-free with compiles and Precompile workers on
    // other threads (GuestMemory::Write + InvalidateRange is not, while Precompile may read those bytes).
    virtual void Write(uint32_t address, const void* data, uint32_t size) noexcept = 0;
    // Like Write, but copies under the engine lock without invalidating yet; caller must call InvalidateIfChanged (or
    // InvalidateRange) before resuming guest code. Useful for atomic multi-write patch passes (e.g. Gecko code lists)
    // where two patches overwrite the same address back to its original word within one batch.
    virtual void WriteDeferred(uint32_t address, const void* data, uint32_t size) noexcept = 0;
    // Time base source for mftb (deterministic clock of the embedder); null = 0.
    virtual void SetTimebase(TimebaseFn timebase, void* user) noexcept = 0;
    // Asks running guest code to stop at its next dispatch (thread-safe).
    virtual void RequestStop() noexcept = 0;
    // Drops all compiled code. Callable anywhere: between runs (the memory is reused at once), or from a hook, a store
    // handler or another thread while guest code runs (the memory is reused at the next compile of any activation,
    // after every activation was stopped at a C++ boundary and its suspended frames made to return through dispatch).
    virtual void Flush() noexcept = 0;

    // ---- Ahead-of-time compilation (thread-safe; never blocks running guest code for longer than an install).
    // Queues guest function entries for background compilation (or loading from the disk cache) on worker threads.
    // Typical use: after loading main.dol, Precompile its function entries (src/loader finds them); after the game
    // links a .rel module, Precompile the module's. Code that changes later is invalidated as usual.
    virtual void Precompile(const uint32_t* pcs, size_t count) noexcept = 0;
    // Blocks until every queued Precompile entry is done.
    virtual void WaitForPrecompile() noexcept = 0;
    // Blocks until every record queued for the disk cache is written.
    virtual void FlushDiskCache() noexcept = 0;
    virtual CompileStats GetCompileStats() const noexcept = 0;
};

}  // namespace poyo
