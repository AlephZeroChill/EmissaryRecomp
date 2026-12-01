#include "mem/exec_memory.h"

#include "base/base.h"
#include "mem/vm.h"

#include <algorithm>
#if defined(__linux__)
#include <sys/mman.h>
#endif

namespace poyopc {

namespace {
// Reach between any code byte and any data byte: the whole [code, data) pair must fit in it.
#if defined(POYO_HOST_X64)
constexpr uint64_t kMaxReach = uint64_t{1} << 31;  // RIP-relative disp32
#else
constexpr uint64_t kMaxReach = (uint64_t{1} << 32) - (uint64_t{1} << 16);  // ADRP +-4 GiB, u32 code offsets
#endif
}  // namespace

ExecMemory::ExecMemory() noexcept = default;

ExecMemory::~ExecMemory() {
    if (rw_ && rw_ != rx_) vm::UnmapViewAnywhere(rw_, codeSize_);
    if (jit_) jit_->Release();
    // reservation_'s destructor unmaps the RX view and the data arena.
}

std::unique_ptr<ExecMemory> ExecMemory::Create(uint64_t codeBytes, uint64_t dataBytes, std::string* error) noexcept {
    std::unique_ptr<ExecMemory> memory(new ExecMemory());
    if (!memory->Build(codeBytes, dataBytes, error)) return nullptr;
    return memory;
}

bool ExecMemory::Build(uint64_t codeBytes, uint64_t dataBytes, std::string* error) noexcept {
    const uint64_t granule = vm::MapGranularity();
    const uint64_t reqCode = codeBytes ? codeBytes : 1;
    const uint64_t reqData = dataBytes ? dataBytes : 1;
    if (reqCode > kMaxReach || reqData > kMaxReach) {
        if (error) *error = "code + data arenas exceed the host's code-to-data reach";
        return false;
    }
    const uint64_t code = AlignUp(reqCode, granule);
    const uint64_t data = AlignUp(reqData, granule);
    if (code < reqCode || data < reqData || code > kMaxReach || data > kMaxReach - code) {
        if (error) *error = "code + data arenas exceed the host's code-to-data reach";
        return false;
    }
#if defined(__APPLE__)
    jit_ = std::make_unique<vm::JitRegion>();
    if (!jit_->Create(code, data, kMaxReach, error)) return false;
    rx_ = rw_ = jit_->code;
    data_ = jit_->data;
#else
    // Lazy commit on Windows (SEC_RESERVE + MEM_RESERVE): a 256 MiB code + 32 MiB data arena starts at 0 commit charge
    // and commits chunks on demand in AllocCode / AllocData (W^X preserved: rw_ committed RW, rx_ committed RX).
    vm::SharedObject object;
    if (!object.Create(code, true, error, /*lazy=*/true)) return false;
    reservation_ = std::make_unique<vm::Reservation>();
    if (!reservation_->Reserve(code + data, 0, error)) return false;
    if (!reservation_->View(object, 0, 0, code, vm::Access::ReadExecute, error)) return false;
    if (!reservation_->Private(code, data, vm::Access::ReadWrite, error, /*lazy=*/true)) return false;
    rw_ = vm::MapViewAnywhere(object, 0, code, vm::Access::ReadWrite, error);
    if (!rw_) return false;
    rx_ = reservation_->data();
    data_ = rx_ + code;
    object.Close();  // the two views keep it
#endif
    codeSize_ = code;
    coldBase_ = code >= 4 * granule ? AlignUp(code * 5 / 8, granule) : code;
    if (code >= (16ull << 20)) {
        // Reserve a 2 MiB-aligned contiguous Tier 2 hot zone right below coldBase_ (12.5% of code = 32 MiB on 256 MiB).
        constexpr uint64_t kHuge = 2ull << 20;
        const uint64_t alignedCold = AlignUp(code * 5 / 8, kHuge);
        const uint64_t alignedT2 = AlignUp(code / 2, kHuge);
        if (alignedT2 < alignedCold && alignedCold < code) {
            tier2Base_ = alignedT2;
            coldBase_ = alignedCold;
        } else {
            tier2Base_ = coldBase_;
        }
    } else {
        tier2Base_ = coldBase_;
    }
    tier2Used_ = static_cast<uint32_t>(tier2Base_);
    coldUsed_ = static_cast<uint32_t>(coldBase_);
    dataSize_ = data;
    commitGranule_ = granule;
#if defined(__linux__) && defined(MADV_HUGEPAGE)
    if (tier2Base_ < coldBase_) {
        ::madvise(rx_ + tier2Base_, coldBase_ - tier2Base_, MADV_HUGEPAGE);
        if (rw_ != rx_) ::madvise(rw_ + tier2Base_, coldBase_ - tier2Base_, MADV_HUGEPAGE);
    }
#endif
#if defined(_WIN32)
    codeCommitted_ = 0;
    tier2Committed_ = tier2Base_;
    coldCommitted_ = coldBase_;
    dataCommitted_ = 0;
#else
    codeCommitted_ = tier2Base_;
    tier2Committed_ = coldBase_;
    coldCommitted_ = code;
    dataCommitted_ = data;
#endif
    return true;
}

uint32_t ExecMemory::AllocCode(uint64_t size, uint64_t align) noexcept {
    if (align == 0 || (align & (align - 1)) != 0) return kNoSpace;
    const uint64_t at = AlignUp(codeUsed_, align);
    if (at < codeUsed_ || at > tier2Base_ || size > tier2Base_ - at) return kNoSpace;
    const uint64_t need = at + size;
    if (need > codeCommitted_) {
        const uint64_t next = std::min(tier2Base_, AlignUp(need, commitGranule_));
        const uint64_t delta = next - codeCommitted_;
        if (!vm::Commit(rw_ + codeCommitted_, delta, vm::Access::ReadWrite)) return kNoSpace;
        if (rx_ != rw_ && !vm::Commit(rx_ + codeCommitted_, delta, vm::Access::ReadExecute)) return kNoSpace;
        codeCommitted_ = next;
    }
    codeUsed_ = static_cast<uint32_t>(need);
    return static_cast<uint32_t>(at);
}

uint32_t ExecMemory::AllocTier2(uint64_t size, uint64_t align) noexcept {
    if (tier2Base_ == coldBase_) return AllocCode(size, align);
    if (align == 0 || (align & (align - 1)) != 0) return kNoSpace;
    const uint64_t at = AlignUp(tier2Used_, align);
    if (at < tier2Used_ || at > coldBase_ || size > coldBase_ - at) return kNoSpace;
    const uint64_t need = at + size;
    if (need > tier2Committed_) {
        const uint64_t next = std::min(coldBase_, AlignUp(need, commitGranule_));
        const uint64_t delta = next - tier2Committed_;
        if (!vm::Commit(rw_ + tier2Committed_, delta, vm::Access::ReadWrite)) return kNoSpace;
        if (rx_ != rw_ && !vm::Commit(rx_ + tier2Committed_, delta, vm::Access::ReadExecute)) return kNoSpace;
        tier2Committed_ = next;
    }
    tier2Used_ = static_cast<uint32_t>(need);
    return static_cast<uint32_t>(at);
}

uint32_t ExecMemory::AllocCold(uint64_t size, uint64_t align) noexcept {
    if (coldBase_ == codeSize_) return AllocCode(size, align);
    if (align == 0 || (align & (align - 1)) != 0) return kNoSpace;
    const uint64_t at = AlignUp(coldUsed_, align);
    if (at < coldUsed_ || at > codeSize_ || size > codeSize_ - at) return kNoSpace;
    const uint64_t need = at + size;
    if (need > coldCommitted_) {
        const uint64_t next = std::min(codeSize_, AlignUp(need, commitGranule_));
        const uint64_t delta = next - coldCommitted_;
        if (!vm::Commit(rw_ + coldCommitted_, delta, vm::Access::ReadWrite)) return kNoSpace;
        if (rx_ != rw_ && !vm::Commit(rx_ + coldCommitted_, delta, vm::Access::ReadExecute)) return kNoSpace;
        coldCommitted_ = next;
    }
    coldUsed_ = static_cast<uint32_t>(need);
    return static_cast<uint32_t>(at);
}

void ExecMemory::BeginWrite() noexcept { vm::JitWriteProtect(true); }

void ExecMemory::Publish(uint32_t offset, uint64_t size) noexcept {
    vm::JitWriteProtect(false);
    vm::FlushInstructionCache(rx_ + offset, size);
}

void ExecMemory::Reset(uint32_t keep) noexcept {
    codeUsed_ = keep <= tier2Base_ ? keep : static_cast<uint32_t>(tier2Base_);
    tier2Used_ = static_cast<uint32_t>(tier2Base_);
    coldUsed_ = static_cast<uint32_t>(coldBase_);
}

uint32_t ExecMemory::AllocData(uint64_t size, uint64_t align) noexcept {
    if (align == 0 || (align & (align - 1)) != 0) return kNoSpace;
    const uint64_t at = AlignUp(dataUsed_, align);
    if (at < dataUsed_ || at > dataSize_ || size > dataSize_ - at) return kNoSpace;
    const uint64_t need = at + size;
    if (need > dataCommitted_) {
        const uint64_t next = std::min(dataSize_, AlignUp(need, commitGranule_));
        const uint64_t delta = next - dataCommitted_;
        if (!vm::Commit(data_ + dataCommitted_, delta, vm::Access::ReadWrite)) return kNoSpace;
        dataCommitted_ = next;
    }
    dataUsed_ = static_cast<uint32_t>(need);
    return static_cast<uint32_t>(at);
}

void ExecMemory::ResetData(uint32_t keep) noexcept {
    dataUsed_ = keep <= dataSize_ ? keep : static_cast<uint32_t>(dataSize_);
}

}  // namespace poyopc
