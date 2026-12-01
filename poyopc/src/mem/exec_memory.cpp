#include "mem/exec_memory.h"

#include "base/base.h"
#include "mem/vm.h"

#include <algorithm>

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
    const uint64_t code = AlignUp(codeBytes ? codeBytes : 1, granule);
    const uint64_t data = AlignUp(dataBytes ? dataBytes : 1, granule);
    if (code + data > kMaxReach) {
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
    coldUsed_ = static_cast<uint32_t>(coldBase_);
    dataSize_ = data;
    commitGranule_ = granule;
#if defined(_WIN32)
    codeCommitted_ = 0;
    coldCommitted_ = coldBase_;
    dataCommitted_ = 0;
#else
    codeCommitted_ = coldBase_;
    coldCommitted_ = code;
    dataCommitted_ = data;
#endif
    return true;
}

uint32_t ExecMemory::AllocCode(uint64_t size, uint64_t align) noexcept {
    const uint64_t at = AlignUp(codeUsed_, align);
    if (at + size > coldBase_) return kNoSpace;
    const uint64_t need = at + size;
    if (need > codeCommitted_) {
        const uint64_t next = std::min(coldBase_, AlignUp(need, commitGranule_));
        const uint64_t delta = next - codeCommitted_;
        if (!vm::Commit(rw_ + codeCommitted_, delta, vm::Access::ReadWrite)) return kNoSpace;
        if (rx_ != rw_ && !vm::Commit(rx_ + codeCommitted_, delta, vm::Access::ReadExecute)) return kNoSpace;
        codeCommitted_ = next;
    }
    codeUsed_ = static_cast<uint32_t>(need);
    return static_cast<uint32_t>(at);
}

uint32_t ExecMemory::AllocCold(uint64_t size, uint64_t align) noexcept {
    if (coldBase_ == codeSize_) return AllocCode(size, align);
    const uint64_t at = AlignUp(coldUsed_, align);
    if (at + size > codeSize_) return kNoSpace;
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
    codeUsed_ = keep;
    coldUsed_ = static_cast<uint32_t>(coldBase_);
}

uint32_t ExecMemory::AllocData(uint64_t size, uint64_t align) noexcept {
    const uint64_t at = AlignUp(dataUsed_, align);
    if (at + size > dataSize_) return kNoSpace;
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

void ExecMemory::ResetData(uint32_t keep) noexcept { dataUsed_ = keep; }

}  // namespace poyopc
