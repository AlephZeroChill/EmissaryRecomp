#include "gpu_backend.h"
#include "gx_internal.h"
#include "runtime_log.h"

#include <aurora/aurora.h>
#include <aurora/dff_file.hpp>
#include <aurora/gfx.h>
#include <dolphin/gx/GXAurora.h>
#include <dolphin/gx/GXExtra.h>
#include <dolphin/gx/GXFifo.h>
#include <dolphin/gx/GXFrameBuffer.h>
#include <dolphin/gx/GXGet.h>
#include <dolphin/gx/GXManage.h>
#include <dolphin/gx/GXTexture.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

extern "C" GXFifoObj* GXInit(void* base, u32 size);
extern "C" void aurora_gx_flush_point();
extern "C" void aurora_gx_order_point();
extern "C" void aurora_gx_sync();
extern "C" void aurora_gx_early_display_copy();
extern "C" void aurora_gx_keep_efb_once();
extern "C" void aurora_gx_keep_display_copy_once();

namespace {

inline uint16_t ReadBe16(const uint8_t* p) noexcept {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}
inline uint32_t ReadBe32(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | p[3];
}

// Lightweight Dolphin-compatible .dff recorder tapped directly onto GpuBackend::SubmitFifoBytes.
// Inactive (zero overhead) unless BRAWL_RECORD_DFF=<output.dff> is set in the environment.
// Optional: BRAWL_RECORD_DFF_FRAMES=<start>:<count> (default 200:3).
class DffRecorder {
public:
    DffRecorder() {
        const char* path = std::getenv("BRAWL_RECORD_DFF");
        if (path == nullptr || path[0] == '\0') {
            return;
        }
        m_outPath = path;
        m_enabled = true;
        if (const char* spec = std::getenv("BRAWL_RECORD_DFF_FRAMES"); spec != nullptr && spec[0] != '\0') {
            unsigned long s = 200, c = 3;
            if (std::sscanf(spec, "%lu:%lu", &s, &c) >= 1) {
                m_startFrame = static_cast<uint32_t>(s);
                m_captureFrames = std::max<uint32_t>(1u, static_cast<uint32_t>(c));
            }
        }
        RT_LOGF(RT_TAG_GX, "DFF recorder armed: %s (frames [%u, %u))\n",
                m_outPath.c_str(), m_startFrame, m_startFrame + m_captureFrames);
    }

    bool Active() const noexcept { return m_recording; }
    bool Enabled() const noexcept { return m_enabled && !m_finished; }

    void OnFifoBytes(const uint8_t* data, uint32_t size) {
        if (!m_recording || data == nullptr || size == 0) return;
        const uint32_t basePos = static_cast<uint32_t>(m_curFrame.fifoData.size());
        m_curFrame.fifoData.insert(m_curFrame.fifoData.end(), data, data + size);
        ScanStream(data, size, basePos, false);
    }

    void OnFrameBoundary(GpuBackend& backend) {
        if (!m_enabled || m_finished) return;
        if (m_recording) {
            // Pad FIFO stream to 32-byte WGP alignment and place ring buffer in upper MEM1 so
            // Dolphin FifoPlayer's SetupFifo/LoadRegisters never wraps onto low MEM1 data.
            while ((m_curFrame.fifoData.size() & 31u) != 0) {
                m_curFrame.fifoData.push_back(0u);
            }
            m_curFrame.fifoStart = 0x01600000u;
            m_curFrame.fifoEnd = 0x01700000u;
            m_dff.frames.push_back(std::move(m_curFrame));
            m_curFrame = {};
            if (m_dff.frames.size() >= m_captureFrames) {
                std::string err;
                if (m_dff.save(m_outPath, &err)) {
                    RT_LOGF(RT_TAG_GX, "DFF recorder wrote %zu frames to %s\n",
                            m_dff.frames.size(), m_outPath.c_str());
                } else {
                    RT_LOGF(RT_TAG_GX, "DFF recorder failed writing %s: %s\n",
                            m_outPath.c_str(), err.c_str());
                }
                m_recording = false;
                m_finished = true;
                m_shadowMem1.clear();
                m_shadowMem1.shrink_to_fit();
                m_shadowMem2.clear();
                m_shadowMem2.shrink_to_fit();
                m_shadowValid1.clear();
                m_shadowValid2.clear();
                return;
            }
        } else if (m_frameCounter == m_startFrame) {
            StartCapture(backend);
        }
        ++m_frameCounter;
    }

private:
    static uint32_t CanonicalPhys(uint32_t addr) noexcept {
        if (addr >= 0x80000000u && addr < 0x94000000u) return addr & 0x1FFFFFFFu;
        if (addr >= 0xC0000000u && addr < 0xD4000000u) return addr & 0x1FFFFFFFu;
        return addr;
    }

    const uint8_t* ResolvePhys(uint32_t phys, uint32_t& avail) const noexcept {
        phys = CanonicalPhys(phys);
        if (phys < aurora::dff::kMem1RetailSize) {
            avail = aurora::dff::kMem1RetailSize - phys;
            return static_cast<const uint8_t*>(GuestToHostPtr(0x80000000u | phys, 1));
        }
        if (phys >= 0x10000000u && phys < 0x10000000u + aurora::dff::kMem2RetailSize) {
            const uint32_t off = phys - 0x10000000u;
            avail = aurora::dff::kMem2RetailSize - off;
            return static_cast<const uint8_t*>(GuestToHostPtr(0x90000000u | off, 1));
        }
        avail = 0;
        return nullptr;
    }

    void RecordMemoryRange(uint32_t phys, uint32_t size, uint32_t fifoPos, aurora::dff::MemoryUpdateType type) {
        if (size == 0) return;
        phys = CanonicalPhys(phys);
        uint32_t avail = 0;
        const uint8_t* src = ResolvePhys(phys, avail);
        if (src == nullptr || avail == 0) return;
        size = std::min<uint32_t>(size, avail);

        // Deduplicate against per-byte shadow RAM (aligned to 32-byte blocks).
        const bool isMem2 = phys >= 0x10000000u;
        const uint32_t off = isMem2 ? (phys - 0x10000000u) : phys;
        auto& shadow = isMem2 ? m_shadowMem2 : m_shadowMem1;
        auto& valid = isMem2 ? m_shadowValid2 : m_shadowValid1;
        const uint32_t firstBlk = off >> 5;
        const uint32_t lastBlk = (off + size - 1u) >> 5;

        uint32_t runStart = UINT32_MAX;
        auto flushRun = [&](uint32_t endBlk) {
            if (runStart == UINT32_MAX) return;
            const uint32_t byteStart = runStart << 5;
            const uint32_t byteEnd = std::min<uint32_t>(endBlk << 5, static_cast<uint32_t>(shadow.size()));
            const uint32_t runBytes = byteEnd - byteStart;
            const uint32_t runPhys = isMem2 ? (0x10000000u + byteStart) : byteStart;
            uint32_t runAvail = 0;
            const uint8_t* runSrc = ResolvePhys(runPhys, runAvail);
            if (runSrc != nullptr && runAvail >= runBytes) {
                std::memcpy(shadow.data() + byteStart, runSrc, runBytes);
                for (uint32_t b = runStart; b < endBlk; ++b) valid[b] = 1;
                aurora::dff::MemoryUpdate mu{};
                mu.fifoPosition = fifoPos;
                mu.address = runPhys;
                mu.type = type;
                mu.data.assign(runSrc, runSrc + runBytes);
                m_curFrame.memoryUpdates.push_back(std::move(mu));
            }
            runStart = UINT32_MAX;
        };

        for (uint32_t blk = firstBlk; blk <= lastBlk; ++blk) {
            const uint32_t bOff = blk << 5;
            const uint32_t bLen = std::min<uint32_t>(32u, static_cast<uint32_t>(shadow.size()) - bOff);
            const uint8_t* bSrc = src + (bOff >= off ? (bOff - off) : 0u);
            if (bOff < off) {
                uint32_t a = 0;
                bSrc = ResolvePhys(isMem2 ? (0x10000000u + bOff) : bOff, a);
            }
            const bool dirty = !valid[blk] || (bSrc != nullptr && std::memcmp(shadow.data() + bOff, bSrc, bLen) != 0);
            if (dirty) {
                if (runStart == UINT32_MAX) runStart = blk;
            } else {
                flushRun(blk);
            }
        }
        flushRun(lastBlk + 1u);
    }

    static uint32_t TexSlotFromBp(uint8_t reg) noexcept {
        const uint32_t bank = (reg >= 0xA0) ? 4u : 0u;
        return bank + (reg & 3u);
    }

    void SnapshotTextureSlot(uint32_t slot, uint32_t fifoPos) {
        const uint32_t img0 = m_bp[slot < 4 ? (0x88 + slot) : (0xA8 + (slot - 4))];
        const uint32_t img3 = m_bp[slot < 4 ? (0x94 + slot) : (0xB4 + (slot - 4))];
        const uint32_t mode1 = m_bp[slot < 4 ? (0x84 + slot) : (0xA4 + (slot - 4))];
        const uint32_t phys = (img3 & 0x00FFFFFFu) << 5;
        if (phys == 0) return;
        const uint16_t w = static_cast<uint16_t>((img0 & 0x3FFu) + 1u);
        const uint16_t h = static_cast<uint16_t>(((img0 >> 10) & 0x3FFu) + 1u);
        const uint32_t fmt = (img0 >> 20) & 0xFu;
        const uint8_t maxLod = static_cast<uint8_t>((mode1 >> 8) & 0xFFu);
        const uint8_t mips = static_cast<uint8_t>(std::min<uint32_t>(10u, (maxLod + 15u) >> 4));
        const uint32_t bytes = GXGetTexBufferSize(w, h, static_cast<GXTexFmt>(fmt), mips > 0 ? GX_TRUE : GX_FALSE, mips);
        RecordMemoryRange(phys, bytes, fifoPos, aurora::dff::MemoryUpdateType::TextureMap);
    }

    void StartCapture(GpuBackend& backend) {
        // Materialize any pending GPU-side EFB copies into guest RAM before snapshotting textures.
        backend.FlushAllEfbCopiesToRam();
        GpuHardwareState st{};
        backend.SaveHardwareState(st);
        m_dff = {};
        m_dff.setIsWii(true);
        m_dff.gameId = "RSBE01";
        m_dff.bpMem = st.bpMem;
        m_dff.cpMem = st.cpMem;
        m_dff.xfMem = st.xfMem;
        m_dff.xfRegs = st.xfRegs;
        m_dff.texMem = std::move(st.texMem);
        m_bp = m_dff.bpMem;
        m_cp = m_dff.cpMem;
        m_carry.clear();

        m_shadowMem1.assign(aurora::dff::kMem1RetailSize, 0);
        m_shadowMem2.assign(aurora::dff::kMem2RetailSize, 0);
        m_shadowValid1.assign(aurora::dff::kMem1RetailSize >> 5, 0);
        m_shadowValid2.assign(aurora::dff::kMem2RetailSize >> 5, 0);
        m_curFrame = {};
        m_recording = true;

        // Snapshot already-bound textures and vertex arrays at fifoPosition 0.
        for (uint32_t s = 0; s < 8; ++s) {
            SnapshotTextureSlot(s, 0);
        }
        for (uint32_t a = 0; a < 12; ++a) {
            const uint32_t phys = m_cp[0xA0 + a];
            if (phys != 0) {
                RecordMemoryRange(phys, 65536u, 0, aurora::dff::MemoryUpdateType::VertexStream);
            }
        }
    }

    // Minimal GX FIFO parser for tracking memory references (textures, TLUTs, arrays, display lists).
    void ScanStream(const uint8_t* data, uint32_t size, uint32_t baseFifoPos, bool inDl) {
        const uint8_t* buf = data;
        uint32_t len = size;
        uint32_t posBase = baseFifoPos;
        if (!inDl && !m_carry.empty()) {
            posBase -= static_cast<uint32_t>(m_carry.size());
            m_carry.insert(m_carry.end(), data, data + size);
            buf = m_carry.data();
            len = static_cast<uint32_t>(m_carry.size());
        }

        uint32_t pos = 0;
        while (pos < len) {
            const uint32_t cmdPos = inDl ? baseFifoPos : (posBase + pos);
            const uint8_t op = buf[pos];
            if (op == 0x00u || op == 0x48u) {  // NOP / INVAL_VTX
                ++pos;
                continue;
            }
            if (op == 0x61u) {  // BP
                if (len - pos < 5u) break;
                const uint32_t word = ReadBe32(buf + pos + 1);
                const uint8_t reg = static_cast<uint8_t>(word >> 24);
                const uint32_t val = word & 0x00FFFFFFu;
                m_bp[reg] = val;
                if (reg == 0x65u) {
                    const uint32_t srcPhys = (m_bp[0x64] & 0x00FFFFFFu) << 5;
                    const uint32_t lines = (val >> 10) & 0x7FFu;
                    if (srcPhys != 0 && lines != 0) {
                        RecordMemoryRange(srcPhys, lines * 32u, cmdPos, aurora::dff::MemoryUpdateType::TMEM);
                    }
                } else if ((reg >= 0x94u && reg <= 0x97u) || (reg >= 0xB4u && reg <= 0xB7u)) {
                    SnapshotTextureSlot(TexSlotFromBp(reg), cmdPos);
                }
                pos += 5u;
            } else if (op == 0x08u) {  // CP
                if (len - pos < 6u) break;
                const uint8_t reg = buf[pos + 1];
                const uint32_t val = ReadBe32(buf + pos + 2);
                m_cp[reg] = val;
                pos += 6u;
            } else if (op == 0x10u) {  // XF
                if (len - pos < 5u) break;
                const uint32_t hdr = ReadBe32(buf + pos + 1);
                const uint32_t count = ((hdr >> 16) & 0xFFFFu) + 1u;
                const uint32_t total = 5u + count * 4u;
                if (len - pos < total) break;
                pos += total;
            } else if (op == 0x20u || op == 0x28u || op == 0x30u || op == 0x38u) {  // INDX A/B/C/D
                if (len - pos < 5u) break;
                const uint16_t idx = ReadBe16(buf + pos + 1);
                const uint32_t arrayIdx = (op == 0x20u) ? 12u : (op == 0x28u) ? 13u : (op == 0x30u) ? 14u : 15u;
                const uint32_t base = m_cp[0xA0 + arrayIdx];
                const uint32_t stride = m_cp[0xB0 + arrayIdx];
                if (base != 0 && stride != 0) {
                    const uint16_t count = static_cast<uint16_t>(((buf[pos + 3] >> 4) & 0xFu) + 1u);
                    RecordMemoryRange(base + idx * stride, count * 4u, cmdPos, aurora::dff::MemoryUpdateType::XFData);
                }
                pos += 5u;
            } else if (op == 0x40u) {  // CALL_DL
                if (len - pos < 9u) break;
                const uint32_t dlAddr = ReadBe32(buf + pos + 1);
                const uint32_t dlSize = ReadBe32(buf + pos + 5);
                if (dlAddr != 0 && dlSize != 0) {
                    RecordMemoryRange(dlAddr, dlSize, cmdPos, aurora::dff::MemoryUpdateType::VertexStream);
                    uint32_t avail = 0;
                    if (const uint8_t* dlPtr = ResolvePhys(dlAddr, avail); dlPtr != nullptr) {
                        ScanStream(dlPtr, std::min(dlSize, avail), cmdPos, true);
                    }
                }
                pos += 9u;
            } else if (op >= 0x80u && op <= 0xBFu) {  // DRAW
                if (len - pos < 3u) break;
                const uint32_t vtxFmt = op & 7u;
                const uint16_t vtxCount = ReadBe16(buf + pos + 1);
                const uint32_t vtxSize = ComputeVertexSize(vtxFmt);
                const uint32_t total = 3u + static_cast<uint32_t>(vtxCount) * vtxSize;
                if (len - pos < total) break;
                // Record textures currently bound + any indexed vertex arrays referenced by this draw.
                for (uint32_t s = 0; s < 8; ++s) {
                    SnapshotTextureSlot(s, cmdPos);
                }
                RecordDrawIndexedArrays(vtxFmt, buf + pos + 3, vtxCount, vtxSize, cmdPos);
                pos += total;
            } else {
                ++pos;
            }
        }

        if (!inDl) {
            if (pos < len) {
                std::vector<uint8_t> rem(buf + pos, buf + len);
                m_carry = std::move(rem);
            } else {
                m_carry.clear();
            }
        }
    }

    static uint32_t CompBytes(uint32_t attr, uint32_t cnt, uint32_t type) noexcept {
        if (attr == 11u || attr == 12u) {  // CLR0 / CLR1
            switch (type) {
            case 0: return 2;  // RGB565
            case 1: return 3;  // RGB8
            case 2: return 4;  // RGBX8
            case 3: return 2;  // RGBA4
            case 4: return 3;  // RGBA6
            default: return 4; // RGBA8
            }
        }
        uint32_t n = 1;
        if (attr == 9u) n = cnt ? 3u : 2u;           // POS
        else if (attr == 10u) n = cnt ? 9u : 3u;     // NRM (NBT=9, XYZ=3)
        else if (attr >= 13u) n = cnt ? 2u : 1u;     // TEX0..7
        const uint32_t elem = (type <= 1u) ? 1u : (type <= 3u) ? 2u : 4u;
        return n * elem;
    }

    struct AttrLayout {
        uint8_t vcd = 0;   // 0=none, 1=direct, 2=idx8, 3=idx16
        uint8_t size = 0;
        uint8_t idxCount = 1;
    };

    AttrLayout GetAttrLayout(uint32_t attr, uint32_t fmt) const noexcept {
        const uint32_t vcdLo = m_cp[0x50];
        const uint32_t vcdHi = m_cp[0x60];
        uint32_t mode = 0;
        if (attr <= 8u) mode = (vcdLo >> attr) & 1u;
        else if (attr <= 12u) mode = (vcdLo >> (9u + (attr - 9u) * 2u)) & 3u;
        else mode = (vcdHi >> ((attr - 13u) * 2u)) & 3u;

        AttrLayout out{};
        out.vcd = static_cast<uint8_t>(mode);
        if (mode == 0u) return out;
        if (attr <= 8u) { out.size = 1; return out; }

        const uint32_t vatA = m_cp[0x70 + fmt];
        const uint32_t vatB = m_cp[0x80 + fmt];
        const uint32_t vatC = m_cp[0x90 + fmt];
        uint32_t cnt = 0, type = 0;
        switch (attr) {
        case 9:  cnt = vatA & 1u; type = (vatA >> 1) & 7u; break;
        case 10: cnt = (vatA >> 9) & 1u; type = (vatA >> 10) & 7u;
                 if ((vatA >> 31) & 1u) out.idxCount = 3;
                 break;
        case 11: cnt = (vatA >> 13) & 1u; type = (vatA >> 14) & 7u; break;
        case 12: cnt = (vatA >> 17) & 1u; type = (vatA >> 18) & 7u; break;
        case 13: cnt = (vatA >> 21) & 1u; type = (vatA >> 22) & 7u; break;
        case 14: cnt = vatB & 1u; type = (vatB >> 1) & 7u; break;
        case 15: cnt = (vatB >> 9) & 1u; type = (vatB >> 10) & 7u; break;
        case 16: cnt = (vatB >> 18) & 1u; type = (vatB >> 19) & 7u; break;
        case 17: cnt = (vatB >> 27) & 1u; type = (vatB >> 28) & 7u; break;
        case 18: cnt = (vatC >> 5) & 1u; type = (vatC >> 6) & 7u; break;
        case 19: cnt = (vatC >> 14) & 1u; type = (vatC >> 15) & 7u; break;
        case 20: cnt = (vatC >> 23) & 1u; type = (vatC >> 24) & 7u; break;
        default: break;
        }
        if (mode == 1u) {
            out.size = static_cast<uint8_t>(CompBytes(attr, cnt, type));
        } else {
            out.size = static_cast<uint8_t>((mode == 3u ? 2u : 1u) * out.idxCount);
        }
        return out;
    }

    uint32_t ComputeVertexSize(uint32_t fmt) const noexcept {
        uint32_t sz = 0;
        for (uint32_t a = 0; a <= 20u; ++a) sz += GetAttrLayout(a, fmt).size;
        return sz;
    }

    void RecordDrawIndexedArrays(uint32_t fmt, const uint8_t* verts, uint16_t vtxCount, uint32_t vtxSize,
                                 uint32_t fifoPos) {
        if (vtxCount == 0 || vtxSize == 0) return;
        uint32_t off = 0;
        for (uint32_t a = 0; a <= 20u; ++a) {
            const AttrLayout al = GetAttrLayout(a, fmt);
            if (a >= 9u && (al.vcd == 2u || al.vcd == 3u)) {
                const uint32_t arrIdx = a - 9u;
                const uint32_t base = m_cp[0xA0 + arrIdx];
                const uint32_t stride = m_cp[0xB0 + arrIdx];
                if (base != 0 && stride != 0) {
                    uint32_t maxIdx = 0;
                    for (uint16_t v = 0; v < vtxCount; ++v) {
                        const uint8_t* p = verts + static_cast<size_t>(v) * vtxSize + off;
                        for (uint8_t c = 0; c < al.idxCount; ++c) {
                            const uint32_t idx = (al.vcd == 3u) ? ReadBe16(p + c * 2u) : p[c];
                            if (idx > maxIdx) maxIdx = idx;
                        }
                    }
                    const uint32_t needed = (maxIdx + 1u) * stride + 32u;
                    RecordMemoryRange(base, needed, fifoPos, aurora::dff::MemoryUpdateType::VertexStream);
                }
            }
            off += al.size;
        }
    }

    std::string m_outPath;
    bool m_enabled = false;
    bool m_recording = false;
    bool m_finished = false;
    uint32_t m_startFrame = 200u;
    uint32_t m_captureFrames = 3u;
    uint32_t m_frameCounter = 0u;

    aurora::dff::DffFile m_dff;
    aurora::dff::FrameInfo m_curFrame;
    std::array<uint32_t, 256> m_bp{};
    std::array<uint32_t, 256> m_cp{};
    std::vector<uint8_t> m_carry;
    std::vector<uint8_t> m_shadowMem1;
    std::vector<uint8_t> m_shadowMem2;
    std::vector<uint8_t> m_shadowValid1;
    std::vector<uint8_t> m_shadowValid2;
};

class AuroraGpuBackend final : public GpuBackend {
public:
    void SetGuestRam(uint8_t* mem1, uint32_t mem1Size, uint8_t* mem2, uint32_t mem2Size) override {
        aurora_set_guest_ram_banks(mem1, mem1Size, mem2, mem2Size);
    }

    void SetGuestWriteHooks(GuestWriteGenFn genFn, GuestWriteGenFn fineGenFn,
                            GuestWriteNotifyFn notifyFn) override {
        aurora_set_guest_write_hooks(genFn, notifyFn);
        aurora_set_guest_fine_write_hook(fineGenFn);
    }

    void InitFifo(void* base, uint32_t size) override {
        ::GXInit(base, size);
    }

    void InitFifoBase(void* fifoObj, void* base, uint32_t size) override {
        GXInitFifoBase(static_cast<GXFifoObj*>(fifoObj), base, size);
    }

    void SetCpuFifo(void* fifoObj) override {
        GXSetCPUFifo(static_cast<GXFifoObj*>(fifoObj));
    }

    void SetGpFifo(void* fifoObj) override {
        GXSetGPFifo(static_cast<GXFifoObj*>(fifoObj));
    }

    void SaveCpuFifo(void* fifoObj) override {
        GXSaveCPUFifo(static_cast<GXFifoObj*>(fifoObj));
    }

    void CopyCpuFifoTo(void* dstFifoObj, size_t size) override {
        const GXFifoObj* src = GXGetCPUFifo();
        if (dstFifoObj != nullptr && src != nullptr) {
            std::memcpy(dstFifoObj, src, std::min(size, sizeof(GXFifoObj)));
        }
    }

    void FlushFifo() override {
        GXFlush();
    }

    void SubmitFifoBytes(const uint8_t* data, uint32_t size) override {
        if (m_recorder.Active()) [[unlikely]] {
            m_recorder.OnFifoBytes(data, size);
        }
        aurora_submit_guest_fifo(data, size);
    }

    void FlushPoint() override {
        aurora_gx_flush_point();
    }

    void OrderPoint() override {
        aurora_gx_order_point();
    }

    void Sync() override {
        aurora_gx_sync();
    }

    void DrawDone() override {
        GXDrawDone();
    }

    uint16_t ReadCp16(uint32_t offset) override {
        switch (offset & 0xFEu) {
        case 0x00u: return 0x000Cu;  // CP_SR: cmd_idle | read_idle
        case 0x02u: return m_cpCr;
        case 0x0Eu: return aurora_gx_read_pe_token();
        case 0x10u:
        case 0x12u:
        case 0x14u:
        case 0x16u: {
            uint16_t bbox[4]{};
            aurora_gx_read_bounding_box(bbox);
            return bbox[((offset & 0xFEu) - 0x10u) >> 1];
        }
        default: {
            const uint32_t idx = (offset & 0xFEu) >> 1;
            return idx < m_cpRegs.size() ? m_cpRegs[idx] : 0u;
        }
        }
    }

    void WriteCp16(uint32_t offset, uint16_t value) override {
        const uint32_t reg = offset & 0xFEu;
        if (reg == 0x02u) {
            m_cpCr = value;
        }
        const uint32_t idx = reg >> 1;
        if (idx < m_cpRegs.size()) {
            m_cpRegs[idx] = value;
        }
    }

    uint16_t ReadPe16(uint32_t offset) override {
        switch (offset & 0xFEu) {
        case 0x0Au: return m_peSr;
        case 0x0Eu: return aurora_gx_read_pe_token();
        default: {
            const uint32_t idx = (offset & 0xFEu) >> 1;
            return idx < m_peRegs.size() ? m_peRegs[idx] : 0u;
        }
        }
    }

    void WritePe16(uint32_t offset, uint16_t value) override {
        const uint32_t reg = offset & 0xFEu;
        if (reg == 0x0Au) {
            // PE_SR: bits 2 and 3 are write-1-to-clear interrupt acknowledgments.
            m_peSr = static_cast<uint16_t>((m_peSr & ~(value & 0x000Cu)) | (value & 0x0003u));
            return;
        }
        const uint32_t idx = reg >> 1;
        if (idx < m_peRegs.size()) {
            m_peRegs[idx] = value;
        }
    }

    void SetCopyTexCallback(CopyTexCallback cb) override {
        aurora_set_copy_tex_callback(cb);
    }

    void NotifyTexRamWrite() override {
        aurora_notify_tex_ram_write();
    }

    void FlushEfbCopyToRam(uint32_t guestAddr) override {
        aurora_flush_efb_copy_to_ram(GuestToHostPtr(guestAddr));
    }
    void FlushAllEfbCopiesToRam() override {
        aurora_flush_efb_copies_to_ram();
    }

    void DestroyCopyTex(uint32_t guestAddr) override {
        GXDestroyCopyTex(GuestToHostPtr(guestAddr));
    }

    void WaitForFrameWorker() override {
        aurora_wait_for_frame_worker();
    }

    void EarlyDisplayCopy() override {
        aurora_gx_early_display_copy();
    }

    void KeepEfbOnce() override {
        aurora_gx_keep_efb_once();
    }

    void CopyDispClearOnlyOnce() override {
        aurora_gx_copy_disp_clear_only_once();
    }

    void KeepDisplayCopyOnce() override {
        aurora_gx_keep_display_copy_once();
    }

    uint32_t GetCullMode() override {
        GXCullMode mode = GX_CULL_NONE;
        GXGetCullMode(&mode);
        return static_cast<uint32_t>(mode);
    }

    void SetDiscardDraws(bool discard) override {
        if (m_recorder.Active()) [[unlikely]] {
            discard = false;
        }
        m_discardDraws.store(discard, std::memory_order_release);
        aurora_gx_set_discard_draws(discard);
    }

    bool IsDiscardingDraws() const noexcept override {
        return m_discardDraws.load(std::memory_order_acquire);
    }

    void LoadHardwareState(const GpuHardwareState& state) override {
        aurora_gx_load_hardware_state(state.bpMem.data(), state.cpMem.data(),
                                      state.xfMem.data(), state.xfRegs.data(),
                                      state.texMem.data(), static_cast<uint32_t>(state.texMem.size()));
    }

    void SaveHardwareState(GpuHardwareState& out) override {
        out.texMem.resize(aurora::dff::kTexMemSize, 0);
        aurora_gx_save_hardware_state(out.bpMem.data(), out.cpMem.data(),
                                      out.xfMem.data(), out.xfRegs.data(),
                                      out.texMem.data(), static_cast<uint32_t>(out.texMem.size()));
    }

    void OnFrameBoundary() override {
        if (m_recorder.Enabled()) [[unlikely]] {
            m_recorder.OnFrameBoundary(*this);
        }
    }

private:
    std::atomic<bool> m_discardDraws{false};
    uint16_t m_cpCr = 0;
    uint16_t m_peSr = 0;
    std::array<uint16_t, 128> m_cpRegs{};
    std::array<uint16_t, 128> m_peRegs{};
    DffRecorder m_recorder;
};

AuroraGpuBackend& DefaultAuroraGpuBackend() {
    static AuroraGpuBackend instance;
    return instance;
}

GpuBackend* g_activeGpuBackend = nullptr;

}  // namespace

GpuBackend& GetGpuBackend() noexcept {
    return g_activeGpuBackend != nullptr ? *g_activeGpuBackend : DefaultAuroraGpuBackend();
}

void SetGpuBackend(GpuBackend* backend) noexcept {
    g_activeGpuBackend = backend;
}
