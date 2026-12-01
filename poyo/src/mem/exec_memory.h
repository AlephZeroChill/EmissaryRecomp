// Poyo: executable memory. A code arena (strictly W^X, no mutable data in it) plus an adjacent data arena (RW,
// never executable) for link targets, inline caches and validity flags, placed so every data byte is reachable from
// every code byte (x86-64: RIP-relative disp32, +-2 GiB; AArch64: ADRP, +-4 GiB).
//
//   Linux / Windows: the code arena is one shared object mapped twice. The RX view executes (and is what the
//     dispatch table's offsets are relative to); the RW view, elsewhere in the address space, is where code is
//     written: Writable(o) = rw + o, Executable(o) = rx + o. The data arena directly follows the RX view.
//   macOS arm64: one MAP_JIT region; Writable(o) == Executable(o). A thread writes code only between BeginWrite()
//     (pthread_jit_write_protect_np(0): this thread's MAP_JIT pages become writable and NOT executable) and
//     Publish() (protection back on, then sys_icache_invalidate). That thread must not run compiled code in between.
//
// Offsets: code offsets are u32 relative to the RX base. The first AllocCode after Create or Reset(0) returns offset
// 0, which by contract (layout.h: a dispatch entry of 0 is the compile stub) belongs to the runtime's compile stub.
//
// Publication protocol (cross-thread, data-race free under the AArch64 model):
//   1. the compiling thread writes the code (BeginWrite ... Publish) and any data-arena entries it needs;
//   2. Publish(offset, size) makes the bytes visible to instruction fetch on every core (AArch64: DC CVAU + DSB ISH +
//      IC IVAU + DSB ISH, the IC IVAU being broadcast to the inner shareable domain);
//   3. the offset is stored with release semantics (PublishOffset, or a release store into the dispatch table);
//   4. other threads load it with acquire (ObserveOffset) or through the address dependency of compiled code's
//      table load + indirect branch, then branch to rx + offset.
//   No ISB is needed on the observing cores: the code bytes at a published offset were never executed (or fetched as
//   code) since the arena was last reset, so no stale instructions for them can sit in any pipeline; and Reset is only
//   legal at a global safe point, which every thread reaches through a context-synchronizing event (a syscall /
//   futex wait or exception return) before it can execute recycled memory.
// Code is immutable once published: never rewrite published bytes before Reset.
// Entering compiled code from C++ through a function pointer: mark the calling function
// __attribute__((no_sanitize("function"))), or UBSan builds read a type signature in front of the target (JIT code has
// none; in front of offset 0 there is not even a mapping).
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace poyo {

namespace vm {
class Reservation;
struct JitRegion;
}  // namespace vm

class ExecMemory {
public:
    static constexpr uint32_t kNoSpace = 0xFFFFFFFFu;

    // codeBytes and dataBytes are rounded up to the mapping granularity. Fails (null + *error) when the OS refuses
    // or when code + data would break the reach requirement.
    static std::unique_ptr<ExecMemory> Create(uint64_t codeBytes, uint64_t dataBytes,
                                              std::string* error = nullptr) noexcept;
    ~ExecMemory();
    ExecMemory(const ExecMemory&) = delete;
    ExecMemory& operator=(const ExecMemory&) = delete;

    // ---- Code arena (single writer: the compiling thread owns allocation and writing).
    // Three bump pointers inside one RX/RW arena:
    //   [0, dragoonBase_)          Baseline hot code (stubs at offset 0, then Tier 1 regions)
    //   [dragoonBase_, coldBase_)  Dragoon hot code (2 MiB-aligned, MADV_HUGEPAGE on Linux: packed Tier 2 regions)
    //   [coldBase_, codeSize_)     cold stubs for both Baseline and Dragoon
    // Small arenas (< 16 MiB, unit tests / worker scratch) set dragoonBase_ == coldBase_ so AllocDragoon falls back to
    // AllocCode; very small arenas (< 4 granules) set coldBase_ == codeSize_ so AllocCold falls back to AllocCode too.
    uint32_t AllocCode(uint64_t size, uint64_t align = 16) noexcept;
    uint32_t AllocDragoon(uint64_t size, uint64_t align = 16) noexcept;
    uint32_t AllocCold(uint64_t size, uint64_t align = 16) noexcept;
    uint8_t* Writable(uint32_t offset) const noexcept { return rw_ + offset; }
    const uint8_t* Executable(uint32_t offset) const noexcept { return rx_ + offset; }
    void BeginWrite() noexcept;
    void Publish(uint32_t offset, uint64_t size) noexcept;
    // Drops every byte from `keep` on (keep = the stub's and other permanent thunks' end, or 0) and resets Dragoon & cold.
    void Reset(uint32_t keep = 0) noexcept;
    uint32_t codeUsed() const noexcept { return baseline_.used; }
    uint32_t dragoonUsed() const noexcept { return dragoon_.used - static_cast<uint32_t>(dragoon_.base); }
    uint32_t coldUsed() const noexcept { return cold_.used - static_cast<uint32_t>(cold_.base); }
    uint64_t hotCapacity() const noexcept { return baseline_.limit; }
    uint64_t dragoonCapacity() const noexcept { return dragoon_.limit - dragoon_.base; }
    uint64_t coldCapacity() const noexcept { return cold_.limit - cold_.base; }
    uint64_t codeCapacity() const noexcept { return codeSize_; }
    const uint8_t* codeBase() const noexcept { return rx_; }

    // ---- Data arena (RW, never executable).
    uint32_t AllocData(uint64_t size, uint64_t align = 64) noexcept;
    uint8_t* Data(uint32_t offset) const noexcept { return data_ + offset; }
    void ResetData(uint32_t keep = 0) noexcept;
    uint32_t dataUsed() const noexcept { return dataUsed_; }
    uint64_t dataCapacity() const noexcept { return dataSize_; }
    uint8_t* dataBase() const noexcept { return data_; }

    // Whether this host uses a separate writable view (false on macOS: Writable == Executable).
    bool dualMapped() const noexcept { return rw_ != rx_; }

private:
    struct CodeZone {
        uint64_t base = 0;
        uint64_t limit = 0;
        uint64_t committed = 0;
        uint32_t used = 0;
    };
    ExecMemory() noexcept;
    bool Build(uint64_t codeBytes, uint64_t dataBytes, std::string* error) noexcept;
    uint32_t AllocInZone(CodeZone& zone, uint64_t size, uint64_t align) noexcept;

    std::unique_ptr<vm::Reservation> reservation_;  // Linux / Windows: RX view + data arena
    std::unique_ptr<vm::JitRegion> jit_;            // macOS
    uint8_t* rx_ = nullptr;
    uint8_t* rw_ = nullptr;
    uint8_t* data_ = nullptr;
    uint64_t codeSize_ = 0;
    uint64_t dataSize_ = 0;
    uint64_t dataCommitted_ = 0;
    uint64_t commitGranule_ = 0;
    CodeZone baseline_;
    CodeZone dragoon_;
    CodeZone cold_;
    uint32_t dataUsed_ = 0;
};

// Release store / acquire load of a published code offset (a dispatch-table entry, a link slot in the data arena).
inline void PublishOffset(uint32_t* slot, uint32_t offset) noexcept { __atomic_store_n(slot, offset, __ATOMIC_RELEASE); }
inline uint32_t ObserveOffset(const uint32_t* slot) noexcept { return __atomic_load_n(slot, __ATOMIC_ACQUIRE); }

}  // namespace poyo
