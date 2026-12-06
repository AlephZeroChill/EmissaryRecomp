// SPDX-License-Identifier: GPL-2.0-or-later
//
// gc_host AX microcode HLE: a port of Dolphin's (see ax.h). Copyright 2008 Dolphin Emulator Project.
#include "ax.h"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <vector>

namespace gc {

namespace {

// ---- the voice parameter block (AXStructs.h), 16-bit words as the microcode reads them

struct VolumeData {
    uint16_t volume, delta;
};
struct PbMixer {
    VolumeData mainL, mainR, auxAL, auxAR, auxBL, auxBR;
    VolumeData auxBS, mainS, auxAS;  // the microcode's order
};
struct PbItd {
    uint16_t on, addrHi, addrLo, offsetL, offsetR, targetL, targetR;
};
struct PbUpdates {
    uint16_t perMs[5];
    uint16_t dataHi, dataLo;
};
struct PbDpop {
    int16_t mainL, auxAL, auxBL, mainR, auxAR, auxBR, mainS, auxAS, auxBS;
};
struct PbVolEnv {
    int16_t cur, delta;
};
struct PbAddr {
    uint16_t looping, format, loopHi, loopLo, endHi, endLo, curHi, curLo;
};
struct PbAdpcm {
    int16_t coefs[16];
    uint16_t gain, predScale;
    int16_t yn1, yn2;
};
struct PbSrc {
    uint16_t ratioHi, ratioLo, curFrac;
    int16_t last[4];
};
struct PbAdpcmLoop {
    uint16_t predScale, yn1, yn2;
};
struct PbLpf {
    uint16_t on;
    int16_t yn1;
    uint16_t a0;
    int16_t b0;
};
struct AxPb {
    uint16_t nextHi, nextLo, thisHi, thisLo;
    uint16_t srcType, coefSelect, mixerControl;
    uint16_t running, isStream;
    PbMixer mixer;
    PbItd itd;
    PbUpdates updates;
    PbDpop dpop;
    PbVolEnv volEnv;
    uint16_t unknown3[3];
    PbAddr addr;
    PbAdpcm adpcm;
    PbSrc src;
    PbAdpcmLoop adpcmLoop;
    PbLpf lpf;  // absent from the oldest microcode's layout
    uint16_t loopCounter;
    uint16_t padding[24];
};
static_assert(sizeof(AxPb) % 2 == 0);

enum : uint32_t {
    MIX_MAIN_L = 0x000001, MIX_MAIN_L_RAMP = 0x000002, MIX_MAIN_R = 0x000004, MIX_MAIN_R_RAMP = 0x000008,
    MIX_MAIN_S = 0x000010, MIX_MAIN_S_RAMP = 0x000020, MIX_AUXA_L = 0x000040, MIX_AUXA_L_RAMP = 0x000080,
    MIX_AUXA_R = 0x000100, MIX_AUXA_R_RAMP = 0x000200, MIX_AUXA_S = 0x000400, MIX_AUXA_S_RAMP = 0x000800,
    MIX_AUXB_L = 0x001000, MIX_AUXB_L_RAMP = 0x002000, MIX_AUXB_R = 0x004000, MIX_AUXB_R_RAMP = 0x008000,
    MIX_AUXB_S = 0x010000, MIX_AUXB_S_RAMP = 0x020000, MIX_ALL_RAMPS = 0xAAAAAA,
};

enum : uint16_t { SRC_POLYPHASE = 0, SRC_LINEAR = 1, SRC_NEAREST = 2 };

constexpr uint32_t Hilo(uint16_t hi, uint16_t lo) { return (uint32_t{hi} << 16) | lo; }

int16_t ClampS16(int64_t s) { return static_cast<int16_t>(std::clamp<int64_t>(s, -0x8000, 0x7FFF)); }

// ---- the DSP's sample accelerator (DSPAccelerator.cpp), reading ARAM

struct Accelerator {
    const uint8_t* aram;
    uint32_t aramMask;
    AxPb* pb;
    uint32_t start = 0, end = 0, cur = 0;
    uint16_t format = 0;
    int16_t gain = 0, yn1 = 0, yn2 = 0;
    uint16_t predScale = 0;
    bool stopped = false;

    uint8_t Mem(uint32_t a) const { return aram[a & aramMask]; }
    void SetCur(uint32_t a) { cur = a & 0xBFFFFFFFu; }
    void SetYn2(int16_t v) {
        yn2 = v;
        stopped = false;
    }

    void Setup(AxPb* p) {
        pb = p;
        start = Hilo(p->addr.loopHi, p->addr.loopLo) & 0x3FFFFFFFu;
        end = Hilo(p->addr.endHi, p->addr.endLo) & 0x3FFFFFFFu;
        SetCur(Hilo(p->addr.curHi, p->addr.curLo));
        format = p->addr.format;
        yn1 = p->adpcm.yn1;
        SetYn2(p->adpcm.yn2);
        gain = static_cast<int16_t>(p->adpcm.gain);
        predScale = p->adpcm.predScale & 0x7F;
    }

    uint16_t CurrentSample() const {
        switch (format & 3) {
            case 0: {
                const uint16_t v = Mem(cur >> 1);
                return (cur & 1) ? (v & 0xF) : (v >> 4);
            }
            case 1: return Mem(cur);
            case 2: return uint16_t((Mem(cur * 2) << 8) | Mem(cur * 2 + 1));
            default: return 0;
        }
    }

    // The end of the samples: loop (an ADPCM stream keeps its history) or stop the voice.
    void OnEnd() {
        if (pb->addr.looping) {
            predScale = pb->adpcmLoop.predScale & 0x7F;
            if (pb->isStream != 1) {
                yn1 = static_cast<int16_t>(pb->adpcmLoop.yn1);
                SetYn2(static_cast<int16_t>(pb->adpcmLoop.yn2));
            } else {
                SetYn2(yn2);
                pb->loopCounter++;
            }
        } else {
            pb->running = 0;
        }
    }

    int16_t ReadSample(const int16_t* coefs) {
        if (stopped) return 0;
        const uint16_t decode = (format >> 2) & 3;
        int16_t raw = static_cast<int16_t>(CurrentSample());  // decodes 1 and 3 (MMIO input) never used by AX
        const int ci = (predScale >> 4) & 7;
        const int32_t c1 = coefs[ci * 2], c2 = coefs[ci * 2 + 1];
        int16_t val = 0;
        uint32_t step = 0;
        if (decode == 0) {  // ADPCM
            raw &= 0xF;
            const int scale = 1 << (predScale & 0xF);
            if (raw >= 8) raw = static_cast<int16_t>(raw - 16);
            const int32_t v = scale * raw + ((0x400 + c1 * yn1 + c2 * yn2) >> 11);
            val = static_cast<int16_t>(std::clamp<int32_t>(v, -0x7FFF, 0x7FFF));
            step = 2;
            yn2 = yn1;
            yn1 = val;
            cur += 1;
            if ((end & 0xF) == 0x0 && cur == end) {
                cur = start + 1;
            } else if ((end & 0xF) == 0x1 && cur == end - 1) {
                cur = start;
            } else if ((cur & 15) == 0) {
                predScale = Mem((cur & ~15u) >> 1);
                cur += 2;
                step += 2;
            }
        } else {  // PCM
            static constexpr uint8_t kGainShift[4] = {11, 0, 16, 0};
            const uint8_t gs = kGainShift[(format >> 4) & 3];
            const int32_t v = ((int32_t{gain} * raw) >> gs) + ((c1 * yn1) >> gs) + ((c2 * yn2) >> gs);
            val = static_cast<int16_t>(v);
            yn2 = yn1;
            yn1 = val;
            step = 2;
            if (decode != 1) cur += 1;
        }
        if (cur == end + step - 1) {
            cur = start;
            stopped = true;
            OnEnd();
        }
        SetCur(cur);
        return val;
    }
};

// ---- the voice pipeline (AXVoice.h)

template <typename Input>
uint32_t Resample(Input in, int16_t* out, uint32_t count, int16_t* last, uint32_t pos, uint32_t ratio, uint16_t srcType,
                  const int16_t* coeffs) {
    int read = 0;
    if (srcType == SRC_POLYPHASE && coeffs) {
        int16_t t[4];
        uint32_t idx = 0;
        for (int i = 0; i < 4; ++i) t[idx++ & 3] = last[i];
        for (uint32_t i = 0; i < count; ++i) {
            pos += ratio;
            while (pos >= 0x10000) {
                t[idx++ & 3] = in(read++);
                pos -= 0x10000;
            }
            const int16_t* c = &coeffs[((pos & 0xFFFF) >> 9) << 2];
            const int64_t t0 = t[idx++ & 3], t1 = t[idx++ & 3], t2 = t[idx++ & 3], t3 = t[idx++ & 3];
            out[i] = ClampS16((t0 * c[0] + t1 * c[1] + t2 * c[2] + t3 * c[3]) >> 15);
        }
        for (int i = 3; i >= 0; --i) last[i] = t[--idx & 3];
    } else if (srcType == SRC_LINEAR || srcType == SRC_POLYPHASE) {
        int16_t t[4];
        uint32_t idx = 0;
        for (int i = 0; i < 4; ++i) t[idx++ & 3] = last[i];
        for (uint32_t i = 0; i < count; ++i) {
            pos += ratio;
            while (pos >= 0x10000) {
                t[idx++ & 3] = in(read++);
                pos -= 0x10000;
            }
            const uint16_t frac = pos & 0xFFFF, inv = static_cast<uint16_t>(-frac);
            if (frac) {
                const int32_t s0 = t[idx++ & 3], s1 = t[idx++ & 3];
                out[i] = static_cast<int16_t>((s0 * inv + s1 * frac) >> 16);
                idx += 2;
            } else {
                out[i] = t[idx++ & 3];
                idx += 3;
            }
        }
        for (int i = 3; i >= 0; --i) last[i] = t[--idx & 3];
    } else {  // nearest
        for (uint32_t i = 0; i < count; ++i) out[i] = in(i);
        std::memcpy(last, out + count - 4, 4 * sizeof(int16_t));
    }
    return pos;
}

void MixAdd(int* out, const int16_t* in, uint32_t count, VolumeData* vd, int16_t* dpop, bool ramp) {
    uint16_t& volume = vd->volume;
    const uint16_t delta = ramp ? vd->delta : 0;
    for (uint32_t i = 0; i < count; ++i) {
        const int16_t s = ClampS16((int64_t{in[i]} * volume) >> 15);
        out[i] += s;
        volume = static_cast<uint16_t>(volume + delta);
        *dpop = s;
    }
}

void ProcessVoice(Accelerator& acc, AxPb& pb, int* const* bus, uint32_t count, uint32_t mctrl, const int16_t* coeffs) {
    if (pb.running != 1) return;
    int16_t samples[32];
    acc.Setup(&pb);
    if (coeffs) coeffs += (pb.coefSelect & 3) * 0x200;
    const uint32_t pos = Resample([&acc, &pb](int) { return acc.ReadSample(pb.adpcm.coefs); }, samples, count,
                                  pb.src.last, pb.src.curFrac, Hilo(pb.src.ratioHi, pb.src.ratioLo), pb.srcType,
                                  coeffs);
    pb.src.curFrac = static_cast<uint16_t>(pos);
    pb.addr.curHi = static_cast<uint16_t>(acc.cur >> 16);
    pb.addr.curLo = static_cast<uint16_t>(acc.cur);
    pb.adpcm.yn1 = acc.yn1;
    pb.adpcm.yn2 = acc.yn2;
    pb.adpcm.predScale = acc.predScale;

    for (uint32_t i = 0; i < count; ++i) {
        samples[i] = ClampS16((int32_t{samples[i]} * pb.volEnv.cur) >> 15);
        pb.volEnv.cur = static_cast<int16_t>(pb.volEnv.cur + pb.volEnv.delta);
    }
    if (pb.lpf.on) {
        for (uint32_t i = 0; i < count; ++i)
            pb.lpf.yn1 = samples[i] = ClampS16((pb.lpf.a0 * int32_t{samples[i]} + pb.lpf.b0 * int32_t{pb.lpf.yn1}) >> 15);
    }
    struct Route {
        uint32_t on, ramp;
        int busIndex;
        VolumeData PbMixer::*vol;
        int16_t PbDpop::*dpop;
    };
    static constexpr Route kRoutes[] = {
        {MIX_MAIN_L, MIX_MAIN_L_RAMP, 0, &PbMixer::mainL, &PbDpop::mainL},
        {MIX_MAIN_R, MIX_MAIN_R_RAMP, 1, &PbMixer::mainR, &PbDpop::mainR},
        {MIX_MAIN_S, MIX_MAIN_S_RAMP, 2, &PbMixer::mainS, &PbDpop::mainS},
        {MIX_AUXA_L, MIX_AUXA_L_RAMP, 3, &PbMixer::auxAL, &PbDpop::auxAL},
        {MIX_AUXA_R, MIX_AUXA_R_RAMP, 4, &PbMixer::auxAR, &PbDpop::auxAR},
        {MIX_AUXA_S, MIX_AUXA_S_RAMP, 5, &PbMixer::auxAS, &PbDpop::auxAS},
        {MIX_AUXB_L, MIX_AUXB_L_RAMP, 6, &PbMixer::auxBL, &PbDpop::auxBL},
        {MIX_AUXB_R, MIX_AUXB_R_RAMP, 7, &PbMixer::auxBR, &PbDpop::auxBR},
        {MIX_AUXB_S, MIX_AUXB_S_RAMP, 8, &PbMixer::auxBS, &PbDpop::auxBS},
    };
    for (const Route& r : kRoutes)
        if (mctrl & r.on) MixAdd(bus[r.busIndex], samples, count, &(pb.mixer.*r.vol), &(pb.dpop.*r.dpop), mctrl & r.ramp);
}

}  // namespace

bool AxHle::LoadCoefficients(const char* path) {
    FILE* f = std::fopen(path, "rb");
    if (!f) return false;
    uint8_t raw[0x1000];
    const bool ok = std::fread(raw, 1, sizeof raw, f) == sizeof raw && std::fgetc(f) == EOF;
    std::fclose(f);
    if (!ok) return false;
    for (size_t i = 0; i < coeffs_.size(); ++i) coeffs_[i] = static_cast<int16_t>((raw[2 * i] << 8) | raw[2 * i + 1]);
    haveCoeffs_ = true;
    return true;
}

uint16_t AxHle::R16(uint32_t a) const {
    const uint8_t* p = ram + (a & ramMask);
    return uint16_t((p[0] << 8) | p[1]);
}

uint32_t AxHle::R32(uint32_t a) const { return (uint32_t{R16(a)} << 16) | R16(a + 2); }

void AxHle::Write(uint32_t a, const void* src, uint32_t size) { write(writeUser, a & ramMask, src, size); }

void AxHle::WriteS32(uint32_t a, const int* src, uint32_t count) {
    uint8_t b[kSamples * 4];
    for (uint32_t done = 0; done < count;) {
        const uint32_t n = std::min(count - done, kSamples);
        for (uint32_t i = 0; i < n; ++i) {
            const uint32_t v = static_cast<uint32_t>(src[done + i]);
            b[4 * i] = uint8_t(v >> 24);
            b[4 * i + 1] = uint8_t(v >> 16);
            b[4 * i + 2] = uint8_t(v >> 8);
            b[4 * i + 3] = uint8_t(v);
        }
        Write(a + 4 * done, b, 4 * n);
        done += n;
    }
}

void AxHle::CopyList(uint32_t addr, uint32_t words) {
    if (words >= kListWords) {
        std::fprintf(stderr, "[ax] command list at %08x too large (%u words)\n", addr, words);
        return;
    }
    for (uint32_t i = 0; i < words; ++i) list_[i] = R16(addr + 2 * i);
}

uint32_t AxHle::MixerControl(uint32_t mc) const {
    uint32_t r = 0;
    if (ucodeHash == 0x4E8A8B21u) {
        r |= MIX_MAIN_L | MIX_MAIN_R;
        if (mc & 0x0010) {  // Dolby Pro Logic II
            if ((mc & 0x0006) == 0) r |= MIX_AUXB_L | MIX_AUXB_R;
            if ((mc & 0x0007) == 1) r |= MIX_AUXA_L | MIX_AUXA_R | MIX_AUXA_S;
        } else {
            if (mc & 0x0001) r |= MIX_AUXA_L | MIX_AUXA_R;
            if (mc & 0x0002) r |= MIX_AUXB_L | MIX_AUXB_R;
            if (mc & 0x0004) {
                r |= MIX_MAIN_S;
                if (r & MIX_AUXA_L) r |= MIX_AUXA_S;
                if (r & MIX_AUXB_L) r |= MIX_AUXB_S;
            }
        }
        if (mc & 0x0008) r |= MIX_ALL_RAMPS;
        return r;
    }
    if (mc & 0x0001) r |= MIX_MAIN_L;
    if (mc & 0x0002) r |= MIX_MAIN_R;
    if (mc & 0x0004) r |= MIX_MAIN_S;
    if (mc & 0x0008) r |= MIX_MAIN_L_RAMP | MIX_MAIN_R_RAMP | MIX_MAIN_S_RAMP;
    if (mc & 0x0010) r |= MIX_AUXA_L;
    if (mc & 0x0020) r |= MIX_AUXA_R;
    if (mc & 0x0040) r |= MIX_AUXA_L_RAMP | MIX_AUXA_R_RAMP;
    if (mc & 0x0080) r |= MIX_AUXA_S;
    if (mc & 0x0100) r |= MIX_AUXA_S_RAMP;
    if (mc & 0x0200) r |= MIX_AUXB_L;
    if (mc & 0x0400) r |= MIX_AUXB_R;
    if (mc & 0x0800) r |= MIX_AUXB_L_RAMP | MIX_AUXB_R_RAMP;
    if (mc & 0x1000) r |= MIX_AUXB_S;
    if (mc & 0x2000) r |= MIX_AUXB_S_RAMP;
    return r;
}

// The buses' starting values: per bus a 32-bit start and a 16-bit per-sample delta.
void AxHle::Setup(uint32_t addr) {
    for (int b = 0; b < kBuses; ++b) {
        const int32_t value = static_cast<int32_t>(R32(addr + 6 * b));
        const int16_t delta = static_cast<int16_t>(R16(addr + 6 * b + 4));
        for (uint32_t i = 0; i < kSamples; ++i) bus_[b][i] = value ? value + int32_t(i) * delta : 0;
    }
}

// Mixes a buffer from main memory into main, aux A and aux B, each with its volume (Dolphin reads the same three
// channels for all three).
void AxHle::DownloadAndMix(uint32_t addr, uint16_t volMain, uint16_t volAuxA, uint16_t volAuxB) {
    const uint16_t vols[3] = {volMain, volAuxA, volAuxB};
    for (int g = 0; g < 3; ++g)
        for (int c = 0; c < 3; ++c)
            for (uint32_t k = 0; k < kSamples; ++k) {
                const int64_t s = static_cast<int32_t>(R32(addr + 4 * (c * kSamples + k)));
                bus_[g * 3 + c][k] += static_cast<int32_t>((s * vols[g]) >> 15);
            }
}

void AxHle::ProcessVoices(uint32_t pbAddr) {
    const bool hasLpf = ucodeHash != 0x4E8A8B21u;
    constexpr size_t kLpfOff = offsetof(AxPb, lpf), kLcOff = offsetof(AxPb, loopCounter);
    const uint32_t pbBytes = hasLpf ? sizeof(AxPb) : sizeof(AxPb) - (kLcOff - kLpfOff);
    Accelerator acc{aram, aramMask, nullptr};
    const int16_t* coeffs = haveCoeffs_ ? coeffs_.data() : nullptr;
    for (int guard = 0; pbAddr && guard < 1024; ++guard) {
        AxPb pb{};
        auto* w = reinterpret_cast<uint16_t*>(&pb);
        for (uint32_t i = 0, o = 0; o < pbBytes; o += 2) {
            if (!hasLpf && i * 2 == kLpfOff) i = kLcOff / 2;
            w[i++] = R16(pbAddr + o);
        }
        // Per-millisecond parameter updates: (word offset, value) pairs in main memory.
        uint16_t updates[64];
        const uint32_t updAddr = Hilo(pb.updates.dataHi, pb.updates.dataLo);
        for (int i = 0; i < 64; ++i) updates[i] = R16(updAddr + 2 * i);
        int* bus[kBuses];
        for (int b = 0; b < kBuses; ++b) bus[b] = bus_[b];
        uint32_t first = 0;
        for (int ms = 0; ms < 5; ++ms) {
            const uint32_t n = pb.updates.perMs[ms];
            if (first < 32 && n <= 32 - first)
                for (uint32_t u = first; u < first + n; ++u)
                    if (updates[2 * u] < sizeof(AxPb) / 2) w[updates[2 * u]] = updates[2 * u + 1];
            first += n;
            ProcessVoice(acc, pb, bus, 32, MixerControl(pb.mixerControl), coeffs);
            for (int b = 0; b < kBuses; ++b) bus[b] += 32;
        }
        ++voicesMixed;
        uint8_t out[sizeof(AxPb)];
        for (uint32_t i = 0, o = 0; o < pbBytes; o += 2) {
            if (!hasLpf && i * 2 == kLpfOff) i = kLcOff / 2;
            out[o] = uint8_t(w[i] >> 8);
            out[o + 1] = uint8_t(w[i]);
            ++i;
        }
        Write(pbAddr, out, pbBytes);
        pbAddr = Hilo(pb.nextHi, pb.nextLo);
    }
}

// Aux A or B: its three channels sent to main memory (for the CPU's effects), the returned channels added to main.
void AxHle::MixAux(int aux, uint32_t writeAddr, uint32_t readAddr) {
    const int base = aux ? AuxBL : AuxAL;
    if (writeAddr)
        for (int c = 0; c < 3; ++c) WriteS32(writeAddr + c * kSamples * 4, bus_[base + c], kSamples);
    for (int c = 0; c < 3; ++c)
        for (uint32_t k = 0; k < kSamples; ++k)
            bus_[MainL + c][k] += static_cast<int32_t>(R32(readAddr + 4 * (c * kSamples + k)));
}

void AxHle::UploadLrs(uint32_t addr) {
    for (int c = 0; c < 3; ++c) WriteS32(addr + c * kSamples * 4, bus_[MainL + c], kSamples);
}

void AxHle::SetMainLr(uint32_t addr) {
    for (uint32_t i = 0; i < kSamples; ++i) {
        const int s = static_cast<int32_t>(R32(addr + 4 * i));
        bus_[MainL][i] = bus_[MainR][i] = s;
        bus_[MainS][i] = 0;
    }
}

void AxHle::Compressor(uint16_t threshold, uint16_t releaseFrames, uint32_t tableAddr) {
    bool triggered = false;
    for (uint32_t i = 0; i < kSamples && !triggered; ++i)
        triggered = std::abs(bus_[MainL][i]) > int(threshold) || std::abs(bus_[MainR][i]) > int(threshold);
    constexpr uint32_t kFrameBytes = kSamples * 2;
    uint32_t offset;
    if (triggered) {
        offset = compressorPos_ * kFrameBytes;  // one attack frame
        compressorPos_ = releaseFrames;
    } else if (compressorPos_) {
        --compressorPos_;
        offset = (11 + compressorPos_) * kFrameBytes;  // the release ramps follow the 11 attack ramps
    } else {
        return;
    }
    for (uint32_t i = 0; i < kSamples; ++i) {
        const uint16_t coef = R16(tableAddr + offset + 2 * i);
        bus_[MainL][i] = static_cast<int>((int64_t{bus_[MainL][i]} * coef) >> 15);
        bus_[MainR][i] = static_cast<int>((int64_t{bus_[MainR][i]} * coef) >> 15);
    }
}

// The 5 ms the audio DMA plays: 16-bit stereo, right then left, big-endian; surround to its own buffer.
void AxHle::Output(uint32_t lrAddr, uint32_t surroundAddr) {
    WriteS32(surroundAddr, bus_[MainS], kSamples);
    uint8_t b[kSamples * 4];
    for (uint32_t i = 0; i < kSamples; ++i) {
        const uint16_t l = static_cast<uint16_t>(ClampS16(bus_[MainL][i]));
        const uint16_t r = static_cast<uint16_t>(ClampS16(bus_[MainR][i]));
        b[4 * i] = uint8_t(r >> 8);
        b[4 * i + 1] = uint8_t(r);
        b[4 * i + 2] = uint8_t(l >> 8);
        b[4 * i + 3] = uint8_t(l);
    }
    Write(lrAddr, b, sizeof b);
}

void AxHle::MixAuxBLr(uint32_t upAddr, uint32_t downAddr) {
    WriteS32(upAddr, bus_[AuxBL], kSamples);
    WriteS32(upAddr + kSamples * 4, bus_[AuxBR], kSamples);
    for (int c = 0; c < 2; ++c)
        for (uint32_t i = 0; i < kSamples; ++i) {
            const int s = static_cast<int32_t>(R32(downAddr + 4 * (c * kSamples + i)));
            bus_[AuxBL + c][i] = s;
            bus_[MainL + c][i] += s;
        }
}

void AxHle::SetOppositeLr(uint32_t addr) {
    for (uint32_t i = 0; i < kSamples; ++i) {
        const int s = static_cast<int32_t>(R32(addr + 4 * i));
        bus_[MainL][i] = -s;
        bus_[MainR][i] = s;
        bus_[MainS][i] = 0;
    }
}

void AxHle::SendAuxAndMix(uint32_t auxaUp, uint32_t auxbSUp, uint32_t mainLDown, uint32_t mainRDown,
                          uint32_t auxbLDown, uint32_t auxbRDown) {
    for (int c = 0; c < 3; ++c) WriteS32(auxaUp + c * kSamples * 4, bus_[AuxAL + c], kSamples);
    WriteS32(auxbSUp, bus_[AuxBS], kSamples);
    const int buses[4] = {MainL, MainR, AuxBL, AuxBR};
    const uint32_t addrs[4] = {mainLDown, mainRDown, auxbLDown, auxbRDown};
    for (int d = 0; d < 4; ++d)
        for (uint32_t i = 0; i < kSamples; ++i) bus_[buses[d]][i] += static_cast<int32_t>(R32(addrs[d] + 4 * i));
}

void AxHle::RunList(uint32_t addr, uint32_t words) {
    CopyList(addr, words);
    uint32_t pbAddr = 0, i = 0;
    auto a32 = [&] {
        const uint32_t v = Hilo(list_[i], list_[i + 1]);
        i += 2;
        return v;
    };
    for (bool end = false; !end && i < kListWords;) {
        const uint16_t cmd = list_[i++];
        switch (cmd) {
            case 0x00: Setup(a32()); break;
            case 0x01: {
                const uint32_t a = a32();
                const uint16_t vm = list_[i], va = list_[i + 1], vb = list_[i + 2];
                i += 3;
                DownloadAndMix(a, vm, va, vb);
                break;
            }
            case 0x02: pbAddr = a32(); break;
            case 0x03: ProcessVoices(pbAddr); break;
            case 0x04:
            case 0x05: {
                const uint32_t w = a32(), r = a32();
                MixAux(cmd - 0x04, w, r);
                break;
            }
            case 0x06: UploadLrs(a32()); break;
            case 0x07: SetMainLr(a32()); break;
            case 0x08: i += 10; break;  // unknown
            case 0x09: MixAux(1, 0, a32()); break;
            case 0x0A: case 0x0B: case 0x0C: break;  // no-ops in the known versions
            case 0x0D: {  // more: the list continues elsewhere
                const uint32_t a = a32();
                const uint16_t n = list_[i];
                CopyList(a, n);
                i = 0;
                break;
            }
            case 0x0E: {
                const uint32_t s = a32(), lr = a32();
                Output(lr, s);
                break;
            }
            case 0x0F: end = true; break;
            case 0x10: {
                const uint32_t up = a32(), down = a32();
                MixAuxBLr(up, down);
                break;
            }
            case 0x11: SetOppositeLr(a32()); break;
            case 0x12: {
                const uint16_t threshold = list_[i], frames = list_[i + 1];
                i += 2;
                Compressor(threshold, frames, a32());
                break;
            }
            case 0x13: {
                const uint32_t a = a32(), b = a32(), c = a32(), d = a32(), e = a32(), f = a32();
                SendAuxAndMix(a, b, c, d, e, f);
                break;
            }
            default:
                std::fprintf(stderr, "[ax] unknown command %04x\n", cmd);
                end = true;
                break;
        }
    }
}

}  // namespace gc
