#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

// Hardware-level GPU backend boundary between the PowerPC runtime (FIFO 0xCC008000, CP 0xCC000000,
// PE 0xCC001000, EFB RAM coherency) and the renderer (Aurora today; swappable for .dff playback,
// capture wrappers, or alternate GPU backends).
struct GpuHardwareState {
    std::array<uint32_t, 256> bpMem{};
    std::array<uint32_t, 256> cpMem{};
    std::array<uint32_t, 4096> xfMem{};
    std::array<uint32_t, 88> xfRegs{};
    std::vector<uint8_t> texMem;  // 1 MiB hardware TMEM
};

class GpuBackend {
public:
    using GuestWriteGenFn = uint64_t (*)(const void* hostPtr, size_t size) noexcept;
    using GuestWriteNotifyFn = void (*)(const void* hostPtr, size_t size) noexcept;
    using CopyTexCallback = void (*)(uint32_t physAddr, uint32_t sizeBytes);

    virtual ~GpuBackend() = default;

    // Guest physical RAM mapping (MEM1 24 MiB, MEM2 64 MiB) and page write-tracking hooks.
    virtual void SetGuestRam(uint8_t* mem1, uint32_t mem1Size, uint8_t* mem2, uint32_t mem2Size) = 0;
    virtual void SetGuestWriteHooks(GuestWriteGenFn genFn, GuestWriteGenFn fineGenFn,
                                    GuestWriteNotifyFn notifyFn) = 0;

    // Hardware FIFO lifecycle (translated Revolution SDK GXInit / GX*Fifo / GXFlush).
    virtual void InitFifo(void* base, uint32_t size) = 0;
    virtual void InitFifoBase(void* fifoObj, void* base, uint32_t size) = 0;
    virtual void SetCpuFifo(void* fifoObj) = 0;
    virtual void SetGpFifo(void* fifoObj) = 0;
    virtual void SaveCpuFifo(void* fifoObj) = 0;
    virtual void CopyCpuFifoTo(void* dstFifoObj, size_t size) = 0;
    virtual void FlushFifo() = 0;

    // Hardware FIFO stream (big-endian bytes written to 0xCC008000).
    virtual void SubmitFifoBytes(const uint8_t* data, uint32_t size) = 0;
    virtual void FlushPoint() = 0;
    virtual void OrderPoint() = 0;
    virtual void Sync() = 0;
    virtual void DrawDone() = 0;

    // Hardware CP (0xCC000000..0xFF) and PE (0xCC001000..0xFF) 16-bit MMIO registers.
    virtual uint16_t ReadCp16(uint32_t offset) = 0;
    virtual void WriteCp16(uint32_t offset, uint16_t value) = 0;
    virtual uint16_t ReadPe16(uint32_t offset) = 0;
    virtual void WritePe16(uint32_t offset, uint16_t value) = 0;

    // EFB copy notifications, RAM coherency, and low-latency early-present control.
    virtual void SetCopyTexCallback(CopyTexCallback cb) = 0;
    virtual void NotifyTexRamWrite() = 0;
    virtual void FlushEfbCopyToRam(uint32_t guestAddr) = 0;
    virtual void FlushAllEfbCopiesToRam() = 0;
    virtual void DestroyCopyTex(uint32_t guestAddr) = 0;
    virtual void WaitForFrameWorker() = 0;
    virtual void EarlyDisplayCopy() = 0;
    virtual void KeepEfbOnce() = 0;
    virtual void CopyDispClearOnlyOnce() = 0;
    virtual void KeepDisplayCopyOnce() = 0;

    // Hardware state queries and rollback resimulation discard control.
    virtual uint32_t GetCullMode() = 0;
    virtual void SetDiscardDraws(bool discard) = 0;
    virtual bool IsDiscardingDraws() const noexcept = 0;

    // Full hardware register snapshot load/save (used by .dff capture & replay).
    virtual void LoadHardwareState(const GpuHardwareState& state) = 0;
    virtual void SaveHardwareState(GpuHardwareState& out) = 0;

    // Frame boundary notification (used by BRAWL_RECORD_DFF capture tap).
    virtual void OnFrameBoundary() = 0;
};

GpuBackend& GetGpuBackend() noexcept;
void SetGpuBackend(GpuBackend* backend) noexcept;
